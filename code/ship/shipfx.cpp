/*
 * Copyright (C) Volition, Inc. 1999.  All rights reserved.
 *
 * All source code herein is the property of Volition, Inc. You may not sell 
 * or otherwise commercially exploit the source or things you created based on the 
 * source.
 *
*/

#include "ship/shipfx.h"

#include "globalincs/linklist.h"

#include "ai/ai.h"
#include "asteroid/asteroid.h"
#include "bmpman/bmpman.h"
#include "cmdline/cmdline.h"
#include "debris/debris.h"
#include "debugconsole/console.h"
#include "fireball/fireballs.h"
#include "gamesequence/gamesequence.h"
#include "gamesnd/gamesnd.h"
#include "graphics/matrix.h"
#include "graphics/shadows.h"
#include "hud/hud.h"
#include "hud/hudmessage.h"
#include "io/timer.h"
#include "lighting/lighting.h"
#include "math/fvi.h"
#include "missionui/missionpause.h"
#include "mod_table/mod_table.h"
#include "model/model.h"
#include "network/multi.h"
#include "network/multimsgs.h"
#include "network/multiutil.h"
#include "object/object.h"
#include "object/objectdock.h"
#include "object/objectsnd.h"
#include "parse/parselo.h"
#include "playerman/player.h"
#include "prop/prop.h"
#include "render/3d.h" // needed for View_position, which is used when playing a 3D sound
#include "render/batching.h"
#include "scripting/hook_api.h"
#include "ship/alcubierre_metric.h"
#include "ship/alcubierre_perf.h"
#include "ship/alcubierre_tide_sweep.h"
#include "ship/alcubierre_workers.h"
#include "ship/ship.h"
#include <atomic>
#include <chrono>
#include <memory>
#include "options/Option.h"
#include "ship/shiphit.h"
#include "utils/Random.h"
#include "weapon/muzzleflash.h"
#include "weapon/shockwave.h"
#include "weapon/weapon.h"

#include <array>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdlib>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#include <memory>

#ifndef NDEBUG
extern float flFrametime;
extern int Framecount;
#endif

extern int Cmdline_tbp;

#define SHIP_CANNON_BITMAP "argh"
int Ship_cannon_bitmap = -1;

sound_handle Player_engine_wash_loop = sound_handle::invalid();

extern float splode_level;

const auto OnWarpOutCompleteHook = scripting::OverridableHook<scripting::hooks::ShipSourceConditions>::Factory(
	"On Warp Out Complete", "Called when a ship has completed the warp out animation",
	{{"Self", "ship", "The object that is warping out."}});

const auto OnWarpOutHook = scripting::OverridableHook<scripting::hooks::ShipSourceConditions>::Factory(
	"On Warp Out", "Called when a ship warps out.", {{"Self", "ship", "The object that is warping out."}});

const auto OnWarpInHook = scripting::OverridableHook<scripting::hooks::ShipSourceConditions>::Factory(
	"On Warp In", "Called when a ship warps in.", {{"Self", "ship", "The object that is warping in."}});

static const auto OnAlcubierreWarpPulse = scripting::Hook<scripting::hooks::ShipSourceConditions>::Factory(
	"On Alcubierre Warp Pulse", "Called at the start or end of an Alcubierre transit.",
	{{"Self", "ship", "The warping ship."}, {"Arriving", "boolean", "True for arrival."},
	 {"Forming", "boolean", "True for formation, false for collapse."}});

static void shipfx_remove_submodel_ship_sparks(ship* shipp, int submodel_num)
{
	Assert(submodel_num != -1);

	// maybe no active sparks on submodel
	if (shipp->num_sparks == 0) {
		return;
	}

	for (int spark_num = 0; spark_num < shipp->num_sparks; spark_num++) {
		if (shipp->sparks[spark_num].submodel_num == submodel_num) {
			shipp->sparks[spark_num].end_time = timestamp(1);
		}
	}
}

void model_get_rotating_submodel_axis(vec3d *model_axis, vec3d *world_axis, const polymodel *pm, const polymodel_instance *pmi, int submodel_num, const matrix *objorient);

/**
 * Check if subsystem has live debris and create
 *
 * DKA: 5/26/99 make velocity of debris scale according to size of debris subobject (at least for large subobjects)
 */
static void shipfx_subsystem_maybe_create_live_debris(object *ship_objp, const ship *ship_p, const ship_subsys *subsys, const vec3d *exp_center, float exp_mag, bool no_fireballs = false)
{
	// initializations
	ship *shipp = &Ships[ship_objp->instance];
	polymodel *pm = model_get(Ship_info[ship_p->ship_info_index].model_num);
	polymodel_instance *pmi = model_get_instance(shipp->model_instance_num);
	int submodel_num = subsys->system_info->subobj_num;
	submodel_instance *smi = &pmi->submodel[submodel_num];

	object *live_debris_obj;
	int i, num_live_debris, live_debris_submodel;

	// get number of live debris objects to create
	num_live_debris = pm->submodel[submodel_num].num_live_debris;
	if ((num_live_debris <= 0) || (subsys->flags[Ship::Subsystem_Flags::No_live_debris])) {
		return;
	}

	// make sure the axis point is set
	vec3d model_axis, world_axis, rotvel, world_axis_pt;
	matrix m_rot;	// rotation for debris orient about axis

	if (pm->submodel[submodel_num].rotation_type == MOVEMENT_TYPE_REGULAR || pm->submodel[submodel_num].rotation_type == MOVEMENT_TYPE_INTRINSIC || pm->submodel[submodel_num].rotation_type == MOVEMENT_TYPE_TRIGGERED){
		// get the rotvel
		model_get_rotating_submodel_axis(&model_axis, &world_axis, pm, pmi, submodel_num, &ship_objp->orient);
		vm_vec_copy_scale(&rotvel, &world_axis, smi->current_turn_rate);

		model_instance_local_to_global_point(&world_axis_pt, &smi->canonical_offset, pm, pmi, submodel_num, &ship_objp->orient, &ship_objp->pos);

		vm_quaternion_rotate(&m_rot, smi->cur_angle, &model_axis);
	} else {
		//fix to allow non rotating submodels to use live debris
		vm_vec_zero(&rotvel);
		vm_set_identity(&m_rot);
		vm_vec_zero(&world_axis_pt);
	}

	// create live debris pieces
	for (i=0; i<num_live_debris; i++) {
		live_debris_submodel = pm->submodel[submodel_num].live_debris[i];
		vec3d start_world_pos, start_model_pos, end_world_pos;

		// get start world pos
		vm_vec_zero(&start_world_pos);
		model_instance_local_to_global_point(&start_world_pos, &pm->submodel[live_debris_submodel].offset, pm, pmi, live_debris_submodel, &ship_objp->orient, &ship_objp->pos );

		// convert to model coord of underlying submodel
		model_instance_global_to_local_point(&start_model_pos, &start_world_pos, pm, pmi, submodel_num, &ship_objp->orient, &ship_objp->pos);

		// rotate from submodel coord to world coords
		model_instance_local_to_global_point(&end_world_pos, &start_model_pos, pm, pmi, submodel_num, &ship_objp->orient, &ship_objp->pos);

		int fireball_type = fireball_ship_explosion_type(&Ship_info[ship_p->ship_info_index]);
		if(fireball_type < 0) {
			fireball_type = FIREBALL_EXPLOSION_MEDIUM;
		}

		if (!no_fireballs) {
			// create fireball here.
			fireball_create(&end_world_pos, fireball_type, FIREBALL_MEDIUM_EXPLOSION, OBJ_INDEX(ship_objp), pm->submodel[live_debris_submodel].rad);
		}

		// create debris
		live_debris_obj = debris_create(ship_objp, pm->id, live_debris_submodel, &end_world_pos, exp_center, 1, exp_mag, subsys);

		// only do if debris is created
		if (live_debris_obj) {
			// get radial velocity of debris
			vec3d delta_x, radial_vel;
			vm_vec_sub(&delta_x, &end_world_pos, &world_axis_pt);
			vm_vec_cross(&radial_vel, &rotvel, &delta_x);

			if (Ship_info[ship_p->ship_info_index].flags[Ship::Info_Flags::Knossos_device]) {
				// set velocity to cross center of knossos device
				vec3d rand_vec, vec_to_center;

				float vel_mag = vm_vec_mag_quick(&radial_vel) * 1.3f * (0.9f + 0.2f*frand());
				vm_vec_normalized_dir(&vec_to_center, &world_axis_pt, &end_world_pos);
				vm_vec_rand_vec_quick(&rand_vec);
				vm_vec_scale_add2(&vec_to_center, &rand_vec, 0.2f);
				vm_vec_scale_add2(&live_debris_obj->phys_info.vel, &vec_to_center, vel_mag);

			} else {
				// Get rotation of debris object
				matrix copy = live_debris_obj->orient;
				vm_matrix_x_matrix(&live_debris_obj->orient, &copy, &m_rot);

				// Add radial velocity (at least as large as exp velocity)
				vec3d temp_vel;	// explosion velocity with ship_obj velocity removed
				vm_vec_sub(&temp_vel, &live_debris_obj->phys_info.vel, &ship_objp->phys_info.vel);

				// find magnitudes of radial and temp velocity
				float vel_mag = vm_vec_mag(&temp_vel);
				float rotvel_mag = vm_vec_mag(&radial_vel);

				if (rotvel_mag > 0.1) {
					float scale = (1.2f + 0.2f * frand()) * vel_mag / rotvel_mag;
					// always add *at least* rotvel
					if (scale < 1) {
						scale = 1.0f;
					}

					if (exp_mag > 1) {	// whole ship going down
						scale = exp_mag;
					}

					if (Ship_info[ship_p->ship_info_index].flags[Ship::Info_Flags::Knossos_device]) {
						scale = 1.0f;
					}

					vm_vec_scale_add2(&live_debris_obj->phys_info.vel, &radial_vel, scale);
				}

				// scale up speed of debris if ship_obj > 125, but not for knossos
				if (ship_objp->radius > 250 && !(Ship_info[ship_p->ship_info_index].flags[Ship::Info_Flags::Knossos_device])) {
					vm_vec_scale(&live_debris_obj->phys_info.vel, ship_objp->radius/250.0f);
				}
			}

			shipfx_debris_limit_speed(&Debris[live_debris_obj->instance], ship_p);
		}
	}
}

/**
 * Create debris for ship submodel which has live debris (at ship death)
 * when ship submodel has not already been blown off (and hence liberated live debris)
 */
static void shipfx_maybe_create_live_debris_at_ship_death( object *ship_objp )
{
	// if ship has live debris, detonate that subsystem now
	// search for any submodels which have live debris

	ship *shipp = &Ships[ship_objp->instance];
	polymodel *pm = model_get(Ship_info[shipp->ship_info_index].model_num);
	polymodel_instance *pmi = model_get_instance(shipp->model_instance_num);

	// no subsystems -> no live debris.
	if (Ship_info[shipp->ship_info_index].n_subsystems == 0) {
		return;
	}

	for (auto pss: list_range(&shipp->subsys_list)) {
		if (pss->system_info != nullptr) {
			int submodel_num = pss->system_info->subobj_num;

			// Subsystems without a valid submodel cannot produce live debris
			if (submodel_num < 0 || submodel_num >= pm->n_models) {
				continue;
			}

			// find the submodels which aren't already blown up and have live debris
			if (!pmi->submodel[submodel_num].blown_off && pm->submodel[submodel_num].num_live_debris > 0) {
				vec3d exp_center, tmp = ZERO_VECTOR;
				model_instance_local_to_global_point(&exp_center, &tmp, pm, pmi, submodel_num, &ship_objp->orient, &ship_objp->pos);
				
				// create its debris
				shipfx_subsystem_maybe_create_live_debris(ship_objp, shipp, pss, &exp_center, 3.0f);

				// now set subsystem as blown off, so we only get one copy
				pmi->submodel[submodel_num].blown_off = true;
			}
		}
	}
}

void shipfx_blow_off_subsystem(object *ship_objp, ship *ship_p, const ship_subsys *subsys, const vec3d *exp_center, bool no_explosion, bool no_fireballs)
{
	vec3d subobj_pos;

	model_subsystem	*psub = subsys->system_info;

	get_subsystem_world_pos(ship_objp, subsys, &subobj_pos);

	// get rid of sparks on submodel that is destroyed
	shipfx_remove_submodel_ship_sparks(ship_p, psub->subobj_num);

	// create debris shards
    if (!(subsys->flags[Ship::Subsystem_Flags::Vanished]) && !no_explosion) {
		// default debris shard creation is flag dependent --wookieejedi
		int num_shards;
		if (Disable_all_noncustom_generic_debris ||  
			(Ship_info[ship_p->ship_info_index].flags[Ship::Info_Flags::Disable_all_generic_explosion_debris]) ||
			(subsys->system_info->flags[Model::Subsystem_Flags::Disable_all_generic_explosion_debris])) {
			num_shards = 0;
		} else {
			num_shards = 50;
		}
		shipfx_blow_up_model(ship_objp, psub->subobj_num, num_shards, &subobj_pos, subsys);

		// create live debris objects, if any
		// TODO:  some MULTIPLAYER implications here!!
		shipfx_subsystem_maybe_create_live_debris(ship_objp, ship_p, subsys, exp_center, 1.0f, no_fireballs);
		
		if (!no_fireballs) {
			int fireball_type = fireball_ship_explosion_type(&Ship_info[ship_p->ship_info_index]);
			if(fireball_type < 0) {
				fireball_type = FIREBALL_EXPLOSION_MEDIUM;
			}
			// create first fireball
			fireball_create( &subobj_pos, fireball_type, FIREBALL_MEDIUM_EXPLOSION, OBJ_INDEX(ship_objp), psub->radius );
		}
	}
}

static void shipfx_blow_up_hull(object *obj, const polymodel *pm, const polymodel_instance *pmi, const vec3d *exp_center)
{
	int i;
	ushort sig_save;

	if (!pm) return;

	// in multiplayer, send a debris_hull_create packet.  Save/restore the debris signature
	// when in misison only (since we can create debris pieces before mission starts)
	sig_save = 0;

	if ( (Game_mode & GM_MULTIPLAYER) && (Game_mode & GM_IN_MISSION) ) {
		sig_save = multi_get_next_network_signature( MULTI_SIG_DEBRIS );
		multi_set_network_signature( Ships[obj->instance].debris_net_sig, MULTI_SIG_DEBRIS );
	}

	bool try_live_debris = true;
	for (i=0; i<pm->num_debris_objects; i++ )	{
		if (! pm->submodel[pm->debris_objects[i]].flags[Model::Submodel_flags::Is_live_debris]) {
			vec3d tmp = ZERO_VECTOR;
			model_instance_local_to_global_point(&tmp, &pm->submodel[pm->debris_objects[i]].offset, pm, pmi, 0, &obj->orient, &obj->pos );
			debris_create( obj, pm->id, pm->debris_objects[i], &tmp, exp_center, 1, 3.0f );
		} else {
			if ( try_live_debris ) {
				// only create live debris once
				// this creates *all* the live debris for *all* the currently live subsystems.
				try_live_debris = false;
				shipfx_maybe_create_live_debris_at_ship_death(obj);
			}
		}
		// in multiplayer we need to increment the network signature for each piece of debris we create
		if ( (Game_mode & GM_MULTIPLAYER) && (Game_mode & GM_IN_MISSION) ) {
			multi_assign_network_signature(MULTI_SIG_DEBRIS);
		}
	}

	// restore the debris signature to it's original value.
	if ( (Game_mode & GM_MULTIPLAYER) && (Game_mode & GM_IN_MISSION) ) {
		multi_set_network_signature( sig_save, MULTI_SIG_DEBRIS );
	}
}


/**
 * Creates "ndebris" pieces of debris on random verts of the the "submodel" in the ship's model.
 */
void shipfx_blow_up_model(object *obj, int submodel, int ndebris, const vec3d *exp_center, const ship_subsys *subsys)
{
	int i;

	auto pmi = model_get_instance(Ships[obj->instance].model_instance_num);
	auto pm = model_get(pmi->model_num);

	// if in a multiplayer game -- seed the random number generator with a value that will be the same
	// on all clients in the game -- the net_signature of the object works nicely -- since doing so should
	// ensure that all pieces of debris will get scattered in same direction on all machines
	if ( Game_mode & GM_MULTIPLAYER )
		Random::seed( obj->net_signature );

	// made a change to allow anyone but multiplayer client to blow up hull.  Clients will do it when
	// they get the create packet
	bool use_ship_debris = false;
	if ( submodel == 0 ) {
		shipfx_blow_up_hull(obj, pm, pmi, exp_center);
		use_ship_debris = true;
	}

	for (i=0; i<ndebris; i++ )	{
		// Gets two random points on the surface of a submodel
		vec3d pnt1 = submodel_get_random_point(pm->id, submodel);
		vec3d pnt2 = submodel_get_random_point(pm->id, submodel);

		vec3d tmp, outpnt;

		vm_vec_avg( &tmp, &pnt1, &pnt2 );
		model_instance_local_to_global_point(&outpnt, &tmp, pm, pmi, submodel, &obj->orient, &obj->pos );

		debris_create( obj, use_ship_debris ? Ship_info[Ships[obj->instance].ship_info_index].generic_debris_model_num : -1, -1, &outpnt, exp_center, false, 1.0f, subsys );
	}
}


// =================================================
//          SHIP WARP IN EFFECT CODE
// =================================================


/**
 * Given an ship, find the radius of it as viewed from the front.
 */
static float shipfx_calculate_effect_radius( object *objp, WarpDirection warp_dir )
{
	float rad;
	ship* shipp = &Ships[objp->instance];

	// if docked, we need to calculate the overall cross-sectional radius around the z-axis (longitudinal axis)
	if (object_is_docked(objp) && !( (warp_dir == WarpDirection::WARP_IN && shipp->flags[Ship::Ship_Flags::Same_arrival_warp_when_docked])
									|| (warp_dir == WarpDirection::WARP_OUT && shipp->flags[Ship::Ship_Flags::Same_departure_warp_when_docked]) ))
	{
		rad = dock_calc_max_cross_sectional_radius_perpendicular_to_axis(objp, Z_AXIS);
	}
	// if it's not docked, we can save a lot of work by just using width and height
	else
	{
		//WMC - see if a radius was specified
		const float warp_radius = (warp_dir == WarpDirection::WARP_IN ?
			shipfx_runtime_warp_params(shipp->warpin_params_index) : shipfx_departure_warp_params(*shipp)).radius;
		if (warp_radius > 0.0f)
			return warp_radius;

		float w, h;
		polymodel *pm = model_get(Ship_info[Ships[objp->instance].ship_info_index].model_num);

		w = pm->maxs.xyz.x - pm->mins.xyz.x;
		h = pm->maxs.xyz.y - pm->mins.xyz.y;
	
		if ( w > h )
			rad = w / 2.0f;
		else
			rad = h / 2.0f;
	}

	return rad*3.0f;
}

// How long the stage 1 & stage 2 of warp in effect lasts.
// There are different times for small, medium, and large ships.
// The appropriate values are picked depending on the ship's
// radius.
#define SHIPFX_WARP_DELAY	(2.0f)		// time for warp effect to ramp up before ship moves into it.

// Give object objp, calculate how long it should take the
// ship to go through the warp effect and how fast the ship
// should go.   For reference,  capital ship of 2780m 
// should take 7 seconds to fly through.   Fighters of 30, 
// should take 1.5 seconds to fly through.

#define LARGEST_RAD 1390.0f 
#define LARGEST_RAD_TIME 7.0f

#define SMALLEST_RAD 15.0f
#define SMALLEST_RAD_TIME 1.5f

float shipfx_calculate_warp_time(object *objp, WarpDirection warp_dir, float half_length, float warping_dist)
{
	const auto& shipp = Ships[objp->instance];
	const auto* params = &(warp_dir == WarpDirection::WARP_IN ?
		shipfx_runtime_warp_params(shipp.warpin_params_index) : shipfx_departure_warp_params(shipp));

	// warpin or warpout time defined
	if (params->time > 0.0f) {
		return (float)params->time / 1000.0f;
	}
	// warpin or warpout speed defined
	else if (params->speed > 0.0f) {
		return warping_dist / params->speed;
	}
	// Player warpout
	else if ((warp_dir == WarpDirection::WARP_OUT) && (objp == Player_obj)) {
		if (params->warpout_player_speed > 0.0f) {
			return warping_dist / params->warpout_player_speed;
		} else {
			return warping_dist / Player_warpout_speed;
		}
	}

	// Find rad_percent from 0 to 1, 0 being smallest ship, 1 being largest
	float rad_percent = (half_length-SMALLEST_RAD) / (LARGEST_RAD-SMALLEST_RAD);
    CLAMP(rad_percent, 0.0f, 1.0f);

	float rad_time = rad_percent*(LARGEST_RAD_TIME-SMALLEST_RAD_TIME) + SMALLEST_RAD_TIME;

	return rad_time;
}

// This is called to actually warp this object in
// after all the flashy fx are done, or if the flashy 
// fx don't work for some reason.
void shipfx_actually_warpin(ship *shipp, object *objp)
{
	shipp->flags.remove(Ship::Ship_Flags::Arriving_stage_1);
	shipp->flags.remove(Ship::Ship_Flags::Arriving_stage_2);

	// dock leader needs to handle dockees
	if (object_is_docked(objp)) {
		Assertion(shipp->flags[Ship::Ship_Flags::Dock_leader], "The docked ship warping in (%s) should be the dock leader at this point!\n", shipp->ship_name);
		dock_function_info dfi;
		dock_evaluate_all_docked_objects(objp, &dfi, object_remove_arriving_stage1_ndl_flag_helper);
		dock_evaluate_all_docked_objects(objp, &dfi, object_remove_arriving_stage2_ndl_flag_helper);
		shipp->flags.remove(Ship::Ship_Flags::Dock_leader);	// the dock leader flag is only used for arrival and could interfere with future scripted warpIn() calls
	}

	// let physics in on it too.
	objp->phys_info.flags &= (~PF_WARP_IN);
}

// Validate reference_objnum
static int shipfx_special_warp_objnum_valid(int objnum)
{
	object *special_objp;

	// must be a valid object
	if ((objnum < 0) || (objnum >= MAX_OBJECTS))
		return 0;

	special_objp = &Objects[objnum];

	// must be a ship
	if (special_objp->type != OBJ_SHIP)
		return 0;

	// must be a knossos
	if (!(Ship_info[Ships[special_objp->instance].ship_info_index].flags[Ship::Info_Flags::Knossos_device]))
		return 0;

	return 1;
}

// JAS - code to start the ship doing the warp in effect
// This also starts the animating 3d effect playing.
// There are two modes, stage 1 and stage 2.   Stage 1 is
// when the ship just invisibly waits for a certain time
// period after the effect starts, and then stage 2 begins,
// where the ships flies through the effect at a set
// velocity so it gets through in a certain amount of
// time.
void shipfx_warpin_start( object *objp )
{
	ship *shipp = &Ships[objp->instance];

	if (shipfx_alcubierre_owns_dock_member(objp)) {
		return;
	}

	if (shipp->is_arriving())
	{
		mprintf(( "Ship '%s' is already arriving!\n", shipp->ship_name ));
		return;
	}

	// docked ships who are not dock leaders don't use the warp effect code
	// (the dock leader takes care of the whole group)
	if (object_is_docked(objp) && !(shipp->flags[Ship::Ship_Flags::Dock_leader]))
	{
		return;
	}

	//WMC - Check if scripting handles this.
	if (OnWarpInHook->isActive())
	{
		auto params = scripting::hook_param_list(scripting::hook_param("Self", 'o', objp));
		auto conditions = scripting::hooks::ShipSourceConditions{ shipp };
		if (OnWarpInHook->isOverride(conditions, params)) {
			OnWarpInHook->run(conditions, std::move(params));
			return;
		}
	}

	// if there is no arrival warp, set the flag but don't create the effect
	if (shipp->flags[Ship::Ship_Flags::No_arrival_warp])
	{
		shipp->flags.set(Ship::Ship_Flags::Arriving_stage_1);
		// we don't actually need to set the flag on docked ships, since the flag will be immediately removed
		return;
	}

	Assertion(shipp->warpin_effect != nullptr, "shipfx_warpin_start() was fed a ship with an uninitialized warpin_effect.");
	shipp->warpin_effect->warpStart();

	if (OnWarpInHook->isActive())
	{
		auto params = scripting::hook_param_list(scripting::hook_param("Self", 'o', objp));
		auto conditions = scripting::hooks::ShipSourceConditions{ shipp };
		OnWarpInHook->run(conditions, std::move(params));
	}
}

void shipfx_warpin_frame( object *objp, float frametime )
{
	ship *shipp;

	shipp = &Ships[objp->instance];

	if (shipp->flags[Ship::Ship_Flags::Dying]) {
		shipp->warpin_effect->warpAbort();
		return;
	}

	// for ships with no warp effect, skip to the end
	if (shipp->flags[Ship::Ship_Flags::No_arrival_warp]) {
		shipp->warpin_effect->warpAbort();
		shipfx_actually_warpin(shipp, objp);
	} else
		shipp->warpin_effect->warpFrame(frametime);
}

// This is called to actually warp this object out
// after all the flashy fx are done, or if the flashy fx
// don't work for some reason.  OR to skip the flashy fx.
static void shipfx_actually_warpout(ship *shipp, object *objp)
{
	shipp->flags.remove(Ship::Ship_Flags::Depart_warp);

	// let physics in on it too.
	objp->phys_info.flags &= (~PF_WARP_OUT);

	if (OnWarpOutCompleteHook->isActive()) {
		auto params = scripting::hook_param_list(scripting::hook_param("Self", 'o', objp));
		auto conditions = scripting::hooks::ShipSourceConditions{ shipp };
		if (OnWarpOutCompleteHook->isOverride(conditions, params)) {
			OnWarpOutCompleteHook->run(conditions, std::move(params));
			return;
		}
	}
	
	// Once we get through effect, make the ship go away
	ship_actually_depart(objp->instance);

	if (OnWarpOutCompleteHook->isActive()) {
		auto params = scripting::hook_param_list(scripting::hook_param("Self", 'o', objp));
		auto conditions = scripting::hooks::ShipSourceConditions{shipp};
		OnWarpOutCompleteHook->run(conditions, std::move(params));
	}
}

void WE_Default::compute_warpout_stuff(float *ship_move_time, vec3d *warp_pos)
{
	Assertion(isValid(), "Warp effect must be valid when compute_warpout_stuff() is called!");

	float warp_dist(0.0f), dist_to_plane, ship_move_dist;
	vec3d facing_normal, vec_to_knossos, center_pos;

	auto objp = &Objects[m_objnum];
	auto sip = &Ship_info[m_ship_info_index];

	// find world position of the center of the ship assembly
	vm_vec_unrotate(&center_pos, &actual_local_center, &objp->orient);
	vm_vec_add2(&center_pos, &objp->pos);

	// If we're warping through the knossos, do something different.
	if (m_portal_objnum >= 0)
	{
		auto portal_objp = &Objects[m_portal_objnum];

		// get facing normal from knossos
		vm_vec_sub(&vec_to_knossos, &portal_objp->pos, &center_pos);
		facing_normal = portal_objp->orient.vec.fvec;
		if (vm_vec_dot(&vec_to_knossos, &portal_objp->orient.vec.fvec) > 0.0f) {
			vm_vec_negate(&facing_normal);
		}

		// find position to play the warp ani..
		dist_to_plane = fvi_ray_plane(warp_pos, &portal_objp->pos, &facing_normal, &center_pos, &objp->orient.vec.fvec, 0.0f);

		// calculate distance to warpout point.
		dist_to_plane -= half_length;

		if (dist_to_plane < 0.0f) {
			mprintf(("special warpout started too late\n"));
			dist_to_plane = 0.0f;
		}

		// validate angle
		float max_warpout_angle = 0.707f;	// 45 degree half-angle cone for small ships
		if (Ship_info[Ships[objp->instance].ship_info_index].is_big_or_huge()) {
			max_warpout_angle = 0.866f;	// 30 degree half-angle cone for BIG or HUGE
		}

		if (-vm_vec_dot(&objp->orient.vec.fvec, &facing_normal) < max_warpout_angle) {	// within allowed angle
			mprintf(("special warpout angle exceeded\n"));
		}

		ship_move_dist = dist_to_plane;
	}
	// normal warp
	else
	{
		// If this is a huge ship, set the distance to the length of the ship
		if (sip->is_huge_ship())
		{
			warp_dist = half_length * 2.0f;
		}
		else
		{
			// Now we know our speed. Figure out how far the warp effect will be from here.
			warp_dist = (warping_speed * SHIPFX_WARP_DELAY) + half_length * 1.5f;		// We want to get to 1.5R away from effect
		}

		ship_move_dist = warp_dist - half_length;
	}

	// Calculate time to get to warp effect, before we actually go through it.
	*ship_move_time = ship_move_dist / warping_speed;

	if (m_portal_objnum < 0)
	{
		// project the warp portal in front of us
		vm_vec_scale_add(warp_pos, &center_pos, &objp->orient.vec.fvec, warp_dist);
	}
}

// JAS - code to start the ship doing the warp out effect
// This puts the ship into a mode specified by SF_DEPARTING
// where it flies forward for a set time period at a set
// velocity, then disappears when that time is reached.  This
// also starts the animating 3d effect playing.
static std::unique_ptr<WarpEffect> shipfx_make_native_warpout(int objnum);

WarpoutStartResult shipfx_warpout_start(object* objp)
{
	if (!objp || objp->type != OBJ_SHIP) {
		return WarpoutStartResult::Rejected;
	}
	const object_h departing(objp);
	auto* shipp = &Ships[objp->instance];

	if (shipp->flags[Ship::Ship_Flags::Depart_warp]) {
		mprintf(("Ship is already departing!\n"));
		return WarpoutStartResult::Started;
	}

	// Refuse a second departure before running any script or modifying the assembly.
	if (shipfx_alcubierre_owns_dock_member(objp)) {
		return WarpoutStartResult::Rejected;
	}

	if (OnWarpOutHook->isActive()) {
		auto params = scripting::hook_param_list(scripting::hook_param("Self", 'o', objp));
		auto conditions = scripting::hooks::ShipSourceConditions{ shipp };
		if (OnWarpOutHook->isOverride(conditions, params)) {
			OnWarpOutHook->run(conditions, std::move(params));
			return WarpoutStartResult::ScriptHandled;
		}
	}

	// Evaluating a script override may have moved, replaced, or deleted the ship.
	if (departing.objp_or_null() != objp || objp->flags[Object::Object_Flags::Should_be_dead] ||
	    shipfx_alcubierre_owns_dock_member(objp) || shipp->flags[Ship::Ship_Flags::Depart_warp]) {
		return WarpoutStartResult::Rejected;
	}

	// if we're dying return
	if (shipp->flags[Ship::Ship_Flags::Dying]) {
		return WarpoutStartResult::Rejected;
	}

	// return if disabled
	if (shipp->flags[Ship::Ship_Flags::Disabled]) {
		return WarpoutStartResult::Rejected;
	}

	// Select the per-attempt effect after hooks, without replacing a simultaneous arrival effect.
	if (shipp->warpout_effect && (shipp->warpout_effect->isAlcubierre() || shipp->warpout_effect->isVisualAlcubierre())) {
		// A mission-specified gate still gets conventional handling.
		const bool visual_only = shipp->cue_warpout_visual_only && shipfx_special_warp_objnum_valid(shipp->special_warpout_objnum);
		if (visual_only && !shipp->warpout_effect->isVisualAlcubierre()) {
			shipp->warpout_effect = std::make_unique<WE_Default>(OBJ_INDEX(objp), WarpDirection::WARP_OUT, true);
		} else if (!visual_only && shipp->warpout_effect->isVisualAlcubierre()) {
			shipp->warpout_effect = shipfx_make_native_warpout(OBJ_INDEX(objp));
		}
	}
	const bool alcubierre = shipp->warpout_effect && shipp->warpout_effect->isAlcubierre() &&
	    !shipp->flags[Ship::Ship_Flags::No_departure_warp];
	const bool huge = Ship_info[shipp->ship_info_index].is_huge_ship();
	if (!alcubierre) {
		if (huge) {
			shipp->ship_guardian_threshold = SHIP_GUARDIAN_THRESHOLD_DEFAULT;
		}
		shipfx_alcubierre_buffer_own_warp(objp);
	}

	// don't send ship depart packets for player ships
	if ((MULTIPLAYER_MASTER) && !(objp->flags[Object::Object_Flags::Player_ship])) {
		send_ship_depart_packet(objp);
	}

	// don't do departure wormhole if ship flag is set which indicates no effect
	if (shipp->flags[Ship::Ship_Flags::No_departure_warp]) {
		// DKA 5/25/99 If he's going to warpout, set it.
		// Next line fixes assert in wing cleanup code when no warp effect.
		// NOTE: It also causes shipfx_warpout_frame to be run in ship_process_post
		//   which will make the ship actually depart
		shipp->flags.set(Ship::Ship_Flags::Depart_warp);
		return WarpoutStartResult::Started;
	}

	Assertion(shipp->warpout_effect != nullptr,
			  "shipfx_warpout_start() was fed a ship with an uninitialized warpout_effect.");
	if (!shipp->warpout_effect) {
		return WarpoutStartResult::Rejected;
	}
	const bool started = shipp->warpout_effect->warpStart() != 0;
	if (departing.objp_or_null() != objp) {
		return WarpoutStartResult::Rejected;
	}
	if (alcubierre) {
		if (!started || !shipp->flags[Ship::Ship_Flags::Depart_warp]) {
			return WarpoutStartResult::Rejected;
		}
		if (huge) {
			shipp->ship_guardian_threshold = SHIP_GUARDIAN_THRESHOLD_DEFAULT;
		}
		shipfx_alcubierre_buffer_own_warp(objp);
	}

	const auto result = started || shipp->flags[Ship::Ship_Flags::Depart_warp] ||
	    objp->flags[Object::Object_Flags::Should_be_dead] ? WarpoutStartResult::Started : WarpoutStartResult::Rejected;
	if (OnWarpOutHook->isActive()) {
		auto params = scripting::hook_param_list(scripting::hook_param("Self", 'o', objp));
		auto conditions = scripting::hooks::ShipSourceConditions{ shipp };
		OnWarpOutHook->run(conditions, std::move(params));
	}
	return result;
}

enum class AlcubierreInterruption { Failed, MetricBuffer };

// Recovery must leave neither player controls nor the NPC waiting for a vanished effect.
static void shipfx_recover_interrupted_alcubierre_departure(object* objp, AlcubierreInterruption reason)
{
	if (objp == Player_obj && Player && Player->control_mode != PCM_NORMAL) {
		gameseq_post_event(reason == AlcubierreInterruption::MetricBuffer ?
			GS_EVENT_PLAYER_WARPOUT_INTERCEPTED : GS_EVENT_PLAYER_WARPOUT_FAILED);
	} else if (objp != Player_obj) {
		const auto ai_index = Ships[objp->instance].ai_index;
		if (ai_index >= 0) {
			auto& ai = Ai_info[ai_index];
			// A non-override warp hook can interrupt before the caller enters stage 5.
			if (ai.mode == AIM_WARP_OUT && (ai.submode == AIS_WARP_4 || ai.submode == AIS_WARP_5)) {
				ai.submode = AIS_WARP_1;
				ai.submode_start_time = Missiontime;
			}
		}
	}
}
static void shipfx_interrupt_alcubierre_warpout(object* objp,
	AlcubierreInterruption reason = AlcubierreInterruption::Failed)
{
	shipfx_abort_warpout(objp);
	shipfx_recover_interrupted_alcubierre_departure(objp, reason);
}

void shipfx_warpout_frame( object *objp, float frametime )
{
	ship *shipp;
	shipp = &Ships[objp->instance];

	if (shipp->flags[Ship::Ship_Flags::Dying]) {
		shipp->warpout_effect->warpAbort();
		return;
	}

	//disabled ships should stay on the battlefield if they were disabled during warpout
	//phreak 5/22/03
	if (shipp->flags[Ship::Ship_Flags::Disabled]){
		if (shipp->warpout_effect->isAlcubierre()) {
			shipfx_interrupt_alcubierre_warpout(objp);
		} else {
			shipp->warpout_effect->warpAbort();
		}
        shipp->flags.remove(Ship::Ship_Flags::Depart_dockbay);
        shipp->flags.remove(Ship::Ship_Flags::Depart_warp);
		return;
	}

	// for ships with no warp effect, skip to the end
	if (shipp->flags[Ship::Ship_Flags::No_departure_warp]) {
		shipp->warpout_effect->warpAbort();
		shipfx_actually_warpout(shipp, objp);
	} else
		shipp->warpout_effect->warpFrame(frametime);
}

void shipfx_abort_warpout(object* objp)
{
	if (!objp || objp->type != OBJ_SHIP) {
		return;
	}
	auto& ship = Ships[objp->instance];
	if (ship.warpout_effect && ship.warpout_effect->isAlcubierre()) {
		ship.warpout_effect->warpAbort();
		ship.flags.remove(Ship::Ship_Flags::Depart_warp);
	}
}


//==================================================
// Stuff for keeping track of which ships are in
// whose shadows.


#define w(p)	(*((int *) (p)))
/**
 * Given world point see if it is in a shadow.
 */
bool shipfx_eye_in_shadow( vec3d *eye_pos, object * src_obj, int light_n )
{
	object *objp;
	ship_obj *so;

	vec3d rp0, rp1;
	vec3d light_dir;

	rp0 = *eye_pos;
	
	// get the light dir
	if(!light_get_global_dir(&light_dir, light_n)){
		return false;
	}

	// Find rp1
	for ( so = GET_FIRST(&Ship_obj_list); so != END_OF_LIST(&Ship_obj_list); so = GET_NEXT(so) )	{
		objp = &Objects[so->objnum];
		if (objp->flags[Object::Object_Flags::Should_be_dead])
			continue;

		if ( src_obj != objp )	{
			mc_info mc;

			vm_vec_scale_add( &rp1, &rp0, &light_dir, objp->radius*10.0f );

			mc.model_instance_num = Ships[objp->instance].model_instance_num;
			mc.model_num = Ship_info[Ships[objp->instance].ship_info_index].model_num;
			mc.orient = &objp->orient;
			mc.pos = &objp->pos;
			mc.p0 = &rp0;
			mc.p1 = &rp1;
			mc.flags = MC_CHECK_MODEL | MC_RESPECT_DETAIL_BOX_SPHERE;

			if (model_collide(&mc)) {
				return true;
			}
		}
	}

	for (const auto& p : Props) {
		if (p.has_value()) {
			objp = &Objects[p->objnum];
			if (objp->flags[Object::Object_Flags::Should_be_dead])
				continue;

			if (src_obj != objp) {
				mc_info mc;

				vm_vec_scale_add(&rp1, &rp0, &light_dir, objp->radius * 10.0f);

				mc.model_instance_num = p->model_instance_num;
				mc.model_num = Prop_info[p->prop_info_index].model_num;
				mc.orient = &objp->orient;
				mc.pos = &objp->pos;
				mc.p0 = &rp0;
				mc.p1 = &rp1;
				mc.flags = MC_CHECK_MODEL;

				if (model_collide(&mc)) {
					return true;
				}
			}
		}
	}

	// Check all the big hull debris pieces.
	for (auto &db: Debris)	{
		if ( !(db.flags[Debris_Flags::Used]) || !db.is_hull ){
			continue;
		}

		objp = &Objects[db.objnum];

		vm_vec_scale_add( &rp1, &rp0, &light_dir, objp->radius*10.0f );

		mc_info mc;

		mc.model_instance_num = -1;
		mc.model_num = db.model_num;	// Fill in the model to check
		mc.submodel_num = db.submodel_num;
		mc.orient = &objp->orient;					// The object's orient
		mc.pos = &objp->pos;							// The object's position
		mc.p0 = &rp0;				// Point 1 of ray to check
		mc.p1 = &rp1;					// Point 2 of ray to check
		mc.flags = (MC_CHECK_MODEL | MC_SUBMODEL);

		if (model_collide(&mc))	{
			return true;
		}
	}

	// check cockpit model
	if( Viewer_obj != NULL && Viewer_mode != VM_TOPDOWN ) {
		if ( Viewer_obj->type == OBJ_SHIP && Viewer_obj->instance >= 0 ) {
			ship *shipp = &Ships[Viewer_obj->instance];
			ship_info *sip = &Ship_info[shipp->ship_info_index];

			if(sip->cockpit_model_num > 0) {
				vm_vec_scale_add( &rp1, &rp0, &light_dir, Viewer_obj->radius*2.0f );
				vec3d pos,eye_posi;
				matrix eye_ori;
				object_get_eye(&eye_posi, &eye_ori, Viewer_obj, false);
				vm_vec_unrotate(&pos, &sip->cockpit_offset, &eye_ori);
				vm_vec_add2(&pos, &eye_posi);

				mc_info mc;

				mc.model_instance_num = -1;
				mc.model_num = sip->cockpit_model_num;
				mc.submodel_num = -1;
				mc.orient = &eye_ori;
				mc.pos = &pos;
				mc.p0 = &rp0;
				mc.p1 = &rp1;
				mc.flags = MC_CHECK_MODEL | MC_RESPECT_DETAIL_BOX_SPHERE;

				int mc_result = model_collide(&mc);
				mc.pos = NULL;

				if( mc_result ) {
					if ( mc.t_poly ) {
						polymodel *pm = model_get(sip->cockpit_model_num);
						int tmap_num = w(mc.t_poly+40);

						Assertion (tmap_num < MAX_MODEL_TEXTURES, "Texture map index (%i) exceeded max", tmap_num);
						if (tmap_num >= MAX_MODEL_TEXTURES) { return 0; }
						if( !(pm->maps[tmap_num].is_transparent) && strcmp(bm_get_filename(mc.hit_bitmap), "glass.dds") != 0 ) {
							return true;
						}
					}

					if ( mc.f_poly ) {
						 return true;
					}

					if ( mc.bsp_leaf ) {
						if ( mc.bsp_leaf->tmap_num < 255 ) {
							polymodel *pm = model_get(sip->cockpit_model_num);
							int tmap_num = mc.bsp_leaf->tmap_num;

							Assertion (tmap_num < MAX_MODEL_TEXTURES, "Texture map index (%i) exceeded max", tmap_num);
							if (tmap_num >= MAX_MODEL_TEXTURES) { return 0; }
							if ( !(pm->maps[tmap_num].is_transparent) && strcmp(bm_get_filename(mc.hit_bitmap), "glass.dds") != 0 ) {
								return true;
							}
						} else {
							return true;
						}
					}
				}
			}

			if ( sip->flags[Ship::Info_Flags::Show_ship_model] 
				&& (!Show_ship_only_if_cockpits_enabled || ship_cockpit_enabled(sip)) ) {
				vm_vec_scale_add( &rp1, &rp0, &light_dir, Viewer_obj->radius*10.0f );

				mc_info mc;

				mc.model_instance_num = -1;
				mc.model_num = sip->model_num;
				mc.submodel_num = -1;
				mc.orient = &Viewer_obj->orient;
				mc.pos = &Viewer_obj->pos;
				mc.p0 = &rp0;
				mc.p1 = &rp1;
				mc.flags = MC_CHECK_MODEL | MC_RESPECT_DETAIL_BOX_SPHERE;

				if( model_collide(&mc) ) {
					if ( mc.t_poly ) {
						polymodel *pm = model_get(sip->model_num);
						int tmap_num = w(mc.t_poly+40);

						Assertion (tmap_num < MAX_MODEL_TEXTURES, "Texture map index (%i) exceeded max", tmap_num);
						if (tmap_num >= MAX_MODEL_TEXTURES) { return 0; }
						if ( !(pm->maps[tmap_num].is_transparent) && strcmp(bm_get_filename(mc.hit_bitmap),"glass.dds") != 0 ) {
							return true;
						}
					}

					if ( mc.f_poly ) {
						 return true;
					}

					if ( mc.bsp_leaf ) {
						if ( mc.bsp_leaf->tmap_num < 255 ) {
							polymodel *pm = model_get(sip->model_num);
							int tmap_num = mc.bsp_leaf->tmap_num;

							Assertion (tmap_num < MAX_MODEL_TEXTURES, "Texture map index (%i) exceeded max", tmap_num);
							if (tmap_num >= MAX_MODEL_TEXTURES) { return 0; }
							if ( !(pm->maps[tmap_num].is_transparent) && strcmp(bm_get_filename(mc.hit_bitmap), "glass.dds") != 0 ) {
								return true;
							}
						} else {
							return true;
						}
					}
				}
			}
		}
	}

    // check asteroids
    asteroid *ast = Asteroids;

    if (Asteroid_field.num_initial_asteroids <= 0 )
    {
        return false;
    }

    for (int i = 0 ; i < MAX_ASTEROIDS; i++, ast++)
    {
        if (!(ast->flags & AF_USED))
        {
            continue;
        }

        objp = &Objects[ast->objnum];

        vm_vec_scale_add( &rp1, &rp0, &light_dir, objp->radius*10.0f );

    	mc_info mc;

		mc.model_instance_num = -1;
		mc.model_num = Asteroid_info[ast->asteroid_type].subtypes[ast->asteroid_subtype].model_number;	// Fill in the model to check
		mc.submodel_num = -1;
		mc.orient = &objp->orient;					// The object's orient
		mc.pos = &objp->pos;							// The object's position
		mc.p0 = &rp0;				// Point 1 of ray to check
		mc.p1 = &rp1;					// Point 2 of ray to check
		mc.flags = MC_CHECK_MODEL;

		if (model_collide(&mc))	{
			return true;
		}
    }

	// not in shadow
	return false;
}

//=====================================================================================
// STUFF FOR DOING SHIP GUN FLASHES
//=====================================================================================

#define MAX_FLASHES	128			// How many flashes total
#define FLASH_LIFE_PRIMARY		0.25f			// How long flash lives
#define FLASH_LIFE_SECONDARY	0.50f			// How long flash lives


typedef struct ship_flash {
	int	objnum;					// object number of parent ship
	int	obj_signature;			// signature of that object
	int	light_num;				// which light in the model this uses
	float	life;						// how long this should be around
	float max_life;				// how long this has been around.
} ship_flash;

int Ship_flash_inited = 0;
int Ship_flash_highest = -1;
ship_flash Ship_flash[MAX_FLASHES];

/**
 * Resets the ship flash stuff. Call before each level.
 */
void shipfx_flash_init()
{
	int i;
	
	for (i=0; i<MAX_FLASHES; i++ )	{
		Ship_flash[i].objnum = -1;			// mark as unused
	}
	Ship_flash_highest = -1;
	Ship_flash_inited = 1;	
}


/**
 * Given that a ship fired a weapon, light up the model accordingly.
 */
void shipfx_flash_create(object *objp, int model_num, vec3d *gun_pos, vec3d *gun_dir, int is_primary, int weapon_info_index, int weapon_objnum)
{
	int i;
	int objnum = OBJ_INDEX(objp);

	Assert(Ship_flash_inited);

	polymodel *pm = model_get(model_num);
	int closest_light = -1;
	float d, closest_dist = 0.0f;

	// ALWAYS do this - since this is called once per firing
	// if this is a cannon type weapon, create a muzzle flash
	// HACK - let the flak guns do this on their own since they fire so quickly
	// Also don't create if its the player in the cockpit unless he's also got show_ship_model, provided render_player_mflash isnt on
	bool in_cockpit_view = (Viewer_mode & (VM_EXTERNAL | VM_CHASE | VM_OTHER_SHIP | VM_WARP_CHASE)) == 0;
	bool player_show_ship_model = (
		objp == Player_obj 
		&& Ship_info[Ships[objp->instance].ship_info_index].flags[Ship::Info_Flags::Show_ship_model]
		&& (!Show_ship_only_if_cockpits_enabled || ship_cockpit_enabled(&Ship_info[Ships[objp->instance].ship_info_index])));

	auto* wip = &Weapon_info[weapon_info_index];
	
	if (!(wip->wi_flags[Weapon::Info_Flags::Flak]) &&
		(objp != Player_obj || Render_player_mflash || (!in_cockpit_view || player_show_ship_model))) {
			// if there's a muzzle effect entry, we use that
			if (Weapon_info[weapon_info_index].muzzle_effect.isValid()) {
				matrix gunOrient;
				vm_vector_2_matrix_norm(&gunOrient, gun_dir);

				// spawn particle effect
				auto particleSource = particle::ParticleManager::get()->createSource(Weapon_info[weapon_info_index].muzzle_effect);
				//This should probably end up attached to the subobject, not the object, but it's not that much of a problem since primaries / secondaries rarely move.
				particleSource->setHost(std::make_unique<EffectHostObject>(objp, *gun_pos, gunOrient, true));

				auto *weapon_objp = &Objects[weapon_objnum];
				auto *wp = &Weapons[weapon_objp->instance];

				float radius_mult = 1.f;

				if (wip->render_type == WRT_LASER) {
					radius_mult = wip->weapon_curves.get_output(weapon_info::WeaponCurveOutputs::LASER_RADIUS_MULT, *wp, &wp->modular_curves_instance);
				}

				particleSource->setTriggerRadius(weapon_objp->radius * radius_mult);
				particleSource->setTriggerVelocity(vm_vec_mag_quick(&weapon_objp->phys_info.vel));

				particleSource->finishCreation();
			}
	}

	if ( pm->num_lights < 1 ) return;

	for (i=0; i<pm->num_lights; i++ )	{
		d = vm_vec_dist( &pm->lights[i].pos, gun_pos );
	
		if ( pm->lights[i].type == BSP_LIGHT_TYPE_WEAPON ) {
			if ( (closest_light==-1) || (d<closest_dist) )	{
				closest_light = i;
				closest_dist = d;
			}
		}
	}

	if ( closest_light == -1 ) return;

	int first_slot = -1;

	for (i=0; i<=Ship_flash_highest; i++ )	{
		if ( (first_slot==-1) && (Ship_flash[i].objnum < 0) )	{
			first_slot = i;
		}

		if ( (Ship_flash[i].objnum == objnum) && (Ship_flash[i].obj_signature==objp->signature) )	{
			if ( Ship_flash[i].light_num == closest_light )	{
				// This is already flashing!
				Ship_flash[i].life = 0.0f;
				if ( is_primary )	{
					Ship_flash[i].max_life = FLASH_LIFE_PRIMARY;
				} else {
					Ship_flash[i].max_life = FLASH_LIFE_SECONDARY;
				}
				return;
			}
		}
	}

	if ( first_slot == -1 )	{
		if ( Ship_flash_highest < MAX_FLASHES-1 )	{
			Ship_flash_highest++;
			first_slot = Ship_flash_highest;
		} else {
			return;		// out of flash slots
		}
	}

	Assert( Ship_flash[first_slot].objnum == -1 );

	Ship_flash[first_slot].objnum = objnum;
	Ship_flash[first_slot].obj_signature = objp->signature;
	Ship_flash[first_slot].life = 0.0f;		// Start it up
	if ( is_primary )	{
		Ship_flash[first_slot].max_life = FLASH_LIFE_PRIMARY;
	} else {
		Ship_flash[first_slot].max_life = FLASH_LIFE_SECONDARY;
	}
	Ship_flash[first_slot].light_num = closest_light;		
}

/**
 * Does whatever processing needs to be done each frame.
 */
void shipfx_flash_do_frame(float frametime)
{
	ship_flash *sf;
	int kill_it = 0;
	int i;

	for (i=0, sf = &Ship_flash[0]; i<=Ship_flash_highest; i++, sf++ )	{
		if ( sf->objnum > -1 )	{
			if ( Objects[sf->objnum].signature != sf->obj_signature )	{
				kill_it = 1;
			}
			sf->life += frametime;
			if ( sf->life >= sf->max_life )	kill_it = 1;

			if (kill_it) {
				sf->objnum = -1;
				if ( i == Ship_flash_highest )	{
					while( (Ship_flash_highest>0) && (Ship_flash[Ship_flash_highest].objnum == -1) )	{
						Ship_flash_highest--;
					}
				}
			}	
		}
	}	

}

// Make sparks fly off of ship n.
// sn = spark number to spark, corrosponding to element in
//      ship->hitpos array.  If this isn't -1, it is a just
//      got hit by weapon spark, otherwise pick one randomally.
void shipfx_emit_spark( int n, int sn )
{
	int create_spark = 1;
	object * obj;
	vec3d outpnt;
	ship *shipp = &Ships[n];

	ship_info *sip = &Ship_info[shipp->ship_info_index];
	if(sn > -1 && !sip->impact_spew.isValid())
		return;

	if(sn < 0 && !sip->damage_spew.isValid())
		return;
	
	if ( shipp->num_sparks <= 0 )
		return;

	obj = &Objects[shipp->objnum];

	float hull_percent = get_hull_pct(obj);
	if (hull_percent < 0.001) {
		hull_percent = 0.001f;
	}
	float fraction = 0.1f * obj->radius / hull_percent;
	if (fraction > 1.0f) {
		fraction = 1.0f;
	}

	int spark_num;
	if ( sn == -1 ) {
		spark_num = Random::next(shipp->num_sparks);
	} else {
		spark_num = sn;
	}

	// don't display sparks that have expired
	if ( timestamp_elapsed(shipp->sparks[spark_num].end_time) ) {
		return;
	}

	auto pmi = model_get_instance(shipp->model_instance_num);
	auto pm = model_get(pmi->model_num);

	// get spark position
	if (shipp->sparks[spark_num].submodel_num != -1) {
		model_instance_local_to_global_point(&outpnt, &shipp->sparks[spark_num].pos, pm, pmi, shipp->sparks[spark_num].submodel_num, &obj->orient, &obj->pos);
	} else {
		// rotate sparks correctly with current ship orient
		vm_vec_unrotate(&outpnt, &shipp->sparks[spark_num].pos, &obj->orient);
		vm_vec_add2(&outpnt,&obj->pos);
	}

    // phreak: Mantis 1676 - Re-enable warpout clipping.
	WarpEffect* warp_effect = nullptr;

	if ((shipp->is_arriving()) && (shipp->warpin_effect))
		warp_effect = shipp->warpin_effect.get();
	else if ((shipp->flags[Ship::Ship_Flags::Depart_warp]) && (shipp->warpout_effect))
		warp_effect = shipp->warpout_effect.get();

	if (warp_effect != nullptr && point_is_clipped_by_warp(&outpnt, warp_effect))
		return;

	if ( create_spark )	{
		// TODO: add velocity from rotation if submodel is rotating
		// v_rot = w x r

		// r = outpnt - model_local_to_global_point(0)

		// w = model_local_to_global_dir(
		// model_local_to_global_dir(&out_dir, &in_dir, model_num, submodel_num, &objorient, &objpos);

		vec3d tmp_norm, tmp_vel;
		vm_vec_sub( &tmp_norm, &outpnt, &obj->pos );
		vm_vec_normalize_safe(&tmp_norm);

		tmp_vel = obj->phys_info.vel;
		if ( vm_vec_normalize_safe(&tmp_vel) > 1.0f )	{
			vm_vec_scale_add2(&tmp_norm,&tmp_vel, -2.0f);
			vm_vec_normalize_safe(&tmp_norm);
		}

		vec3d local_norm;
		model_instance_global_to_local_dir(&local_norm, &tmp_norm, pm, pmi, shipp->sparks[spark_num].submodel_num, &obj->orient);

		matrix orient;
		vm_vector_2_matrix_norm(&orient, &local_norm);

		std::unique_ptr<EffectHost> particleHost;
		if (shipp->sparks[spark_num].submodel_num != -1) {
			particleHost = std::make_unique<EffectHostSubmodel>(obj, shipp->sparks[spark_num].submodel_num, shipp->sparks[spark_num].pos, orient);
		}
		else {
			particleHost = std::make_unique<EffectHostObject>(obj, shipp->sparks[spark_num].pos, orient);
		}

		// first time through - set up end time and make heavier initially
		if ( sn > -1 )	{
			// Sparks for first time at this spot
			if (sip->flags[Ship::Info_Flags::Fighter]) {
				if (hull_percent > 0.6f) {
					// sparks only once when hull > 60%
					float spark_duration = (float)pow(2.0f, -5.0f*(hull_percent-1.3f)) * (1.0f + 0.6f*(frand()-0.5f));	// +- 30%
					shipp->sparks[spark_num].end_time = timestamp( (int) (1000.0f * spark_duration) );
				} else {
					// spark never ends when hull < 60% (~277 hr)
					shipp->sparks[spark_num].end_time = timestamp( 100000000 );
				}
			}

			auto source = particle::ParticleManager::get()->createSource(sip->impact_spew);
			source->setHost(std::move(particleHost));
			source->finishCreation();
		} else {
			auto source = particle::ParticleManager::get()->createSource(sip->damage_spew);
			source->setHost(std::move(particleHost));
			source->finishCreation();
		}
	}

	// Select time to do next spark
	shipp->next_hit_spark = timestamp_rand(50,100);
}



//=====================================================================================
// STUFF FOR DOING LARGE SHIP EXPLOSIONS
//=====================================================================================

int	Bs_exp_fire_low = 1;
float	Bs_exp_fire_time_mult = 1.0f;

DCF_BOOL(bs_exp_fire_low, Bs_exp_fire_low)
DCF(bs_exp_fire_time_mult, "Sets multiplier time between fireball in big ship explosion")
{
	float value;

	if (dc_optional_string_either("status", "--status") || dc_optional_string_either("?", "--?")) {
		dc_printf("Bs_exp_fire_time_mult : %f\n", Bs_exp_fire_time_mult);
		return;
	}

	dc_stuff_float(&value);

	CLAMP(value, 0.1f, 5.0f);
	Bs_exp_fire_time_mult = value;
	dc_printf("Bs_exp_fire_time_mult set to %f\n", Bs_exp_fire_time_mult);
}


#define DEBRIS_NONE			0
#define DEBRIS_DRAW			1
#define DEBRIS_FREE			2

typedef struct clip_ship {
	object*			parent_obj;
	float 			length_left;	// uncomsumed length
	matrix			orient;
	physics_info	phys_info;
	vec3d			local_pivot;								// world center of mass position of half ship
	vec3d			model_center_disp_to_orig_center;	// displacement from half ship center to original model center
	vec3d			clip_plane_norm;							// clip plane normal (local [0,0,1] or [0,0,-1])
	float				cur_clip_plane_pt;						// displacement from half ship clip plane to original model center
	float				explosion_vel;
	ubyte				draw_debris[MAX_DEBRIS_OBJECTS];
	int				next_fireball;
} clip_ship;

typedef struct split_ship {
	int used = 0; // 0 if not used, 1 if used
	clip_ship		front_ship;
	clip_ship		back_ship;
	int explosion_flash_timestamp = 0;
	int explosion_flash_started   = 0;
	std::array<sound_handle, NUM_SUB_EXPL_HANDLES> sound_handles;

	split_ship()
	{
		memset(&front_ship, 0, sizeof(front_ship));
		memset(&back_ship, 0, sizeof(back_ship));
		sound_handles.fill(sound_handle::invalid());
	}
} split_ship;


static SCP_vector<split_ship> Split_ships;

static int get_split_ship()
{
	int i;

	// check for an existing free slot
	int max_size = (int)Split_ships.size();
	for (i = 0; i < max_size; i++) {
		if (!Split_ships[i].used)
			return i;
	}

	// Construct default constructed object at the end
	Split_ships.emplace_back();

	return (int)(Split_ships.size() - 1);
}

static void maybe_fireball_wipe(clip_ship* half_ship, sound_handle* sound_handle);
static void split_ship_init( ship* shipp, split_ship* split_shipp )
{
	object* parent_ship_obj = &Objects[shipp->objnum];
	matrix* orient = &parent_ship_obj->orient;
	for (int ii=0; ii<NUM_SUB_EXPL_HANDLES; ++ii) {
		split_shipp->sound_handles[ii] = shipp->sub_expl_sound_handle[ii];
	}

	// play 3d sound for shockwave explosion
	snd_play_3d( gamesnd_get_game_sound(GameSounds::SHOCKWAVE_EXPLODE), &parent_ship_obj->pos, &View_position, 0.0f, NULL, 0, 1.0f, SND_PRIORITY_SINGLE_INSTANCE, NULL, 3.0f );

	// initialize both ships
	split_shipp->front_ship.parent_obj = parent_ship_obj;
	split_shipp->back_ship.parent_obj  = parent_ship_obj;
	split_shipp->explosion_flash_timestamp = timestamp((int)(0.00075f*parent_ship_obj->radius));
	split_shipp->explosion_flash_started = 0;
	split_shipp->front_ship.orient = *orient;
	split_shipp->back_ship.orient  = *orient;
	split_shipp->front_ship.next_fireball = timestamp_rand(0, 100);
	split_shipp->back_ship.next_fireball  = timestamp_rand(0, 100);

	split_shipp->front_ship.clip_plane_norm = vmd_z_vector;
	vm_vec_copy_scale(&split_shipp->back_ship.clip_plane_norm, &vmd_z_vector, -1.0f);

	// find the point at which the ship splits (relative to its pivot)
	polymodel* pm = model_get(Ship_info[shipp->ship_info_index].model_num);
	float init_clip_plane_dist;
	if (pm->num_split_plane > 0) {
		int index = Random::next(pm->num_split_plane);
		init_clip_plane_dist = pm->split_plane[index];
	} else {
		init_clip_plane_dist = 0.5f * (0.5f - frand())*pm->core_radius;
	}

	split_shipp->back_ship.cur_clip_plane_pt =  init_clip_plane_dist;
	split_shipp->front_ship.cur_clip_plane_pt = init_clip_plane_dist;

	float dist;
	dist = (split_shipp->front_ship.cur_clip_plane_pt+pm->maxs.xyz.z)/2.0f;
	vm_vec_copy_scale(&split_shipp->front_ship.local_pivot, &orient->vec.fvec, dist);
	vm_vec_make(&split_shipp->front_ship.model_center_disp_to_orig_center, 0.0f, 0.0f, -dist);
	dist = (split_shipp->back_ship.cur_clip_plane_pt +pm->mins.xyz.z)/2.0f;
	vm_vec_copy_scale(&split_shipp->back_ship.local_pivot, &orient->vec.fvec, dist);
	vm_vec_make(&split_shipp->back_ship.model_center_disp_to_orig_center, 0.0f, 0.0f, -dist);
	vm_vec_add2(&split_shipp->front_ship.local_pivot, &parent_ship_obj->pos );
	vm_vec_add2(&split_shipp->back_ship.local_pivot,  &parent_ship_obj->pos );
	
	// find which debris pieces are in the front and back split ships
	for (int i=0; i<pm->num_debris_objects; i++ )	{
		vec3d temp_pos = ZERO_VECTOR;
		vec3d tmp = ZERO_VECTOR;		
		vec3d tmp1 = pm->submodel[pm->debris_objects[i]].offset;
		// tmp is world position,  temp_pos is world_pivot,  tmp1 is offset from world_pivot (in ship local coord)
		// we don't need to use a model instance here because we're not working with any submodels
		model_local_to_global_point(&tmp, &tmp1, pm, -1, &vmd_identity_matrix, &temp_pos );
		if (tmp.xyz.z > init_clip_plane_dist) {
			split_shipp->front_ship.draw_debris[i] = DEBRIS_DRAW;
			split_shipp->back_ship.draw_debris[i]  = DEBRIS_NONE;
		} else {
			split_shipp->front_ship.draw_debris[i] = DEBRIS_NONE;
			split_shipp->back_ship.draw_debris[i]  = DEBRIS_DRAW;
		}
	}

	// set up physics 
	physics_init( &split_shipp->front_ship.phys_info );
	physics_init( &split_shipp->back_ship.phys_info );
	split_shipp->front_ship.phys_info.flags  |= PF_BALLISTIC;
	split_shipp->back_ship.phys_info.flags |= PF_BALLISTIC;
	split_shipp->front_ship.phys_info.gravity_const = parent_ship_obj->phys_info.gravity_const;
	split_shipp->back_ship.phys_info.gravity_const = parent_ship_obj->phys_info.gravity_const;
	split_shipp->front_ship.phys_info.rotdamp = 10000.0f;
	split_shipp->back_ship.phys_info.rotdamp =  10000.0f;

	// set up explosion vel and relative velocities (assuming mass depends on length)
	float front_length = pm->maxs.xyz.z - split_shipp->front_ship.cur_clip_plane_pt;
	float back_length  = split_shipp->back_ship.cur_clip_plane_pt - pm->mins.xyz.z;
	float ship_length = front_length + back_length;
	split_shipp->front_ship.length_left = front_length;
	split_shipp->back_ship.length_left  = back_length;

	float expl_length_scale = (ship_length - 200.0f) / 2000.0f;
	// s_r_f effects speed of "wipe" and rotvel
	float speed_reduction_factor = (1.0f + 0.001f*parent_ship_obj->radius);
	float explosion_time = (3.0f + expl_length_scale + (frand()-0.5f)) * speed_reduction_factor;
	float long_length = MAX(front_length, back_length);
	float expl_vel = long_length / explosion_time;
	split_shipp->front_ship.explosion_vel = expl_vel;
	split_shipp->back_ship.explosion_vel  = -expl_vel;

	float rel_vel = (0.6f + 0.2f*frand()) * expl_vel * speed_reduction_factor;
	float front_vel = rel_vel * back_length / ship_length;
	float back_vel = -rel_vel * front_length / ship_length;

	// set up rotational vel
	vec3d rotvel;
	vm_vec_rand_vec_quick(&rotvel);
	rotvel.xyz.z = 0.0f;
	vm_vec_normalize(&rotvel);
	vm_vec_scale(&rotvel, 0.15f / speed_reduction_factor);
	split_shipp->front_ship.phys_info.rotvel = rotvel;
	vm_vec_copy_scale(&split_shipp->back_ship.phys_info.rotvel, &rotvel, -(front_length*front_length)/(back_length*back_length));
	split_shipp->front_ship.phys_info.rotvel.xyz.z = parent_ship_obj->phys_info.rotvel.xyz.z;
	split_shipp->back_ship.phys_info.rotvel.xyz.z  = parent_ship_obj->phys_info.rotvel.xyz.z;


	// modify vel of each split ship based on rotvel of parent ship obj
	vec3d temp_rotvel = parent_ship_obj->phys_info.rotvel;
	temp_rotvel.xyz.z = 0.0f;
	vec3d vel_from_rotvel;
	vm_vec_cross(&vel_from_rotvel, &temp_rotvel, &split_shipp->front_ship.local_pivot);
	vm_vec_cross(&vel_from_rotvel, &temp_rotvel, &split_shipp->back_ship.local_pivot);

	// set up velocity and make initial fireballs and particles
	split_shipp->front_ship.phys_info.vel = parent_ship_obj->phys_info.vel;
	split_shipp->back_ship.phys_info.vel  = parent_ship_obj->phys_info.vel;
	maybe_fireball_wipe(&split_shipp->front_ship, split_shipp->sound_handles.data());
	maybe_fireball_wipe(&split_shipp->back_ship, split_shipp->sound_handles.data());
	vm_vec_scale_add2(&split_shipp->front_ship.phys_info.vel, &orient->vec.fvec, front_vel);
	vm_vec_scale_add2(&split_shipp->back_ship.phys_info.vel,  &orient->vec.fvec, back_vel);

	// HANDLE LIVE DEBRIS - blow off if not already gone
	shipfx_maybe_create_live_debris_at_ship_death( parent_ship_obj );
}

void shipfx_queue_render_ship_halves_and_debris(model_draw_list *scene, clip_ship* half_ship, ship *shipp)
{
	polymodel_instance *pmi = model_get_instance(shipp->model_instance_num);
	polymodel *pm = model_get(pmi->model_num);

	// get rotated clip plane normal and world coord of original ship center
	vec3d orig_ship_world_center, clip_plane_norm, model_clip_plane_pt, debris_clip_plane_pt;
	vm_vec_unrotate(&clip_plane_norm, &half_ship->clip_plane_norm, &half_ship->orient);
	vm_vec_unrotate(&orig_ship_world_center, &half_ship->model_center_disp_to_orig_center, &half_ship->orient);
	vm_vec_add2(&orig_ship_world_center, &half_ship->local_pivot);

	// get debris clip plane pt and draw debris
	vm_vec_unrotate(&debris_clip_plane_pt, &half_ship->model_center_disp_to_orig_center, &half_ship->orient);
	vm_vec_add2(&debris_clip_plane_pt, &half_ship->local_pivot);

	// set up render flags
	uint64_t render_flags = MR_NORMAL;

	if (shipp->flags[Ship::Ship_Flags::Glowmaps_disabled]) {
		render_flags |= MR_NO_GLOWMAPS;
	}

	for (int i = 0; i < pm->num_debris_objects; i++ )	{
		// draw DEBRIS_FREE in test only
		if (half_ship->draw_debris[i] == DEBRIS_DRAW) {
			vec3d temp_pos = orig_ship_world_center;
			vec3d tmp = ZERO_VECTOR;
			vec3d tmp1 = pm->submodel[pm->debris_objects[i]].offset;

			// determine if explosion front has past debris piece
			// 67 ~ dist expl moves in 2 frames -- maybe fraction works better
			bool is_live_debris = pm->submodel[pm->debris_objects[i]].flags[Model::Submodel_flags::Is_live_debris];
			int create_debris = 0;
			// front ship
			if (half_ship->explosion_vel > 0) {
				if (half_ship->cur_clip_plane_pt > tmp1.xyz.z + pm->submodel[pm->debris_objects[i]].max.xyz.z - 0.1f*half_ship->explosion_vel) {
					create_debris = 1;
				}
				// back ship
			} else {
				if (half_ship->cur_clip_plane_pt < tmp1.xyz.z + pm->submodel[pm->debris_objects[i]].min.xyz.z - 0.1f*half_ship->explosion_vel) {
					create_debris = 1;
				}
			}

			// Draw debris, but not live debris
			if ( !is_live_debris ) {
				// we don't need to use a model instance here because we're not working with any submodels
				model_local_to_global_point(&tmp, &tmp1, pm, -1, &half_ship->orient, &temp_pos);
				model_render_params render_info;

				render_info.set_clip_plane(debris_clip_plane_pt, clip_plane_norm);
				render_info.set_replacement_textures(pmi->texture_replace);
				render_info.set_flags(render_flags);

				submodel_render_queue(&render_info, scene, pm, pmi, pm->debris_objects[i], &half_ship->orient, &tmp);
			}

			// make free piece of debris
			if ( create_debris ) {
				half_ship->draw_debris[i] = DEBRIS_FREE;		// mark debris to not render with model
				vec3d center_to_debris, debris_vel, radial_vel;
				// do debris create here, but not for live debris
				// debris vel (1) split ship vel (2) split ship rotvel (3) random
				if ( !is_live_debris ) {
					object* debris_obj;
					debris_obj = debris_create(half_ship->parent_obj, pm->id, pm->debris_objects[i], &tmp, &half_ship->local_pivot, 1, 1.0f);
					// AL: make sure debris_obj isn't NULL!
					if ( debris_obj ) {
						vm_vec_scale(&debris_obj->phys_info.rotvel, 4.0f);
						debris_obj->orient = half_ship->orient;

						vm_vec_sub(&center_to_debris, &tmp, &half_ship->local_pivot);
						vm_vec_cross(&debris_vel, &center_to_debris, &half_ship->phys_info.rotvel);
						vm_vec_add2(&debris_vel, &half_ship->phys_info.vel);
						vm_vec_copy_normalize(&radial_vel, &center_to_debris);
						float radial_mag = 10.0f + 30.0f*frand();
						vm_vec_scale_add2(&debris_vel, &radial_vel, radial_mag);
						debris_obj->phys_info.vel = debris_vel;
						shipfx_debris_limit_speed(&Debris[debris_obj->instance], shipp);
					}
				}
			}
		}
	}

	// get model clip plane pt and draw model
	vec3d temp;
	vm_vec_make(&temp, 0.0f, 0.0f, half_ship->cur_clip_plane_pt);
	vm_vec_unrotate(&model_clip_plane_pt, &temp, &half_ship->orient);
	vm_vec_add2(&model_clip_plane_pt, &orig_ship_world_center);

	model_render_params render_info;

	render_info.set_flags(render_flags);
	render_info.set_clip_plane(model_clip_plane_pt, clip_plane_norm);
	render_info.set_replacement_textures(pmi->texture_replace);
	render_info.set_object_number(shipp->objnum);

	if (Ship_info[shipp->ship_info_index].uses_team_colors && !shipp->flags[Ship::Ship_Flags::Render_without_miscmap]) {
		team_color model_team_color;

		bool team_color_set = model_get_team_color(&model_team_color, shipp->team_name, shipp->secondary_team_name, shipp->team_change_timestamp, shipp->team_change_time);

		if (team_color_set) {
			render_info.set_team_color(model_team_color);
		}
	}

	model_render_queue(&render_info, scene, pm->id, &half_ship->orient, &orig_ship_world_center);
}

void shipfx_large_blowup_level_init()
{
	Split_ships.clear();

	if(Ship_cannon_bitmap != -1){
		bm_release(Ship_cannon_bitmap);
		Ship_cannon_bitmap = bm_load(SHIP_CANNON_BITMAP);
	}
}

void shipfx_large_blowup_init(ship *shipp)
{
	int i;

	i = get_split_ship();

	Split_ships[i].used = 1;
	shipp->large_ship_blowup_index = i;

	split_ship_init(shipp, &Split_ships[i] );
}

void shipfx_debris_limit_speed(const debris *db, const ship *shipp)
{
	if(db == NULL || shipp == NULL)
		return;

	object *ship_objp = &Objects[shipp->objnum];
	physics_info *pi = &Objects[db->objnum].phys_info;
	ship_info *sip = &Ship_info[shipp->ship_info_index];

	float curspeed = vm_vec_mag(&pi->vel);
	if(sip->debris_min_speed >= 0.0f && sip->debris_max_speed >= 0.0f)
	{
		float debris_speed = (( sip->debris_max_speed - sip->debris_min_speed ) * frand()) + sip->debris_min_speed;
		if(fabs(curspeed) >= 0.001f)
		{
			float scale = debris_speed / curspeed;
			vm_vec_scale(&pi->vel, scale);
		}
		else
		{
			vm_vec_copy_scale(&pi->vel, &ship_objp->orient.vec.fvec, debris_speed);
		}
	}
	else if(sip->debris_min_speed >= 0.0f)
	{
		if(curspeed < sip->debris_min_speed)
		{
			if(fabs(curspeed) >= 0.001f)
			{
				float scale = sip->debris_min_speed / curspeed;
				vm_vec_scale(&pi->vel, scale);
			}
			else
			{
				vm_vec_copy_scale(&pi->vel, &ship_objp->orient.vec.fvec, sip->debris_min_speed);
			}
		}
	}
	else if(sip->debris_max_speed >= 0.0f)
	{
		if(curspeed > sip->debris_max_speed)
		{
			if(fabs(curspeed) >= 0.001f)
			{
				float scale = sip->debris_max_speed / curspeed;
				vm_vec_scale(&pi->vel, scale);
			}
			else
			{
				vm_vec_copy_scale(&pi->vel, &ship_objp->orient.vec.fvec, sip->debris_max_speed);
			}
		}
	}

	//WMC - Rotational velocity user cap
	float currotvel = vm_vec_mag(&pi->rotvel);
	if(sip->debris_min_rotspeed >= 0.0f && sip->debris_max_rotspeed >= 0.0f)
	{
		float debris_rotspeed = (( sip->debris_max_rotspeed - sip->debris_min_rotspeed ) * frand()) + sip->debris_min_rotspeed;
		if(fabs(currotvel) >= 0.001f)
		{
			float scale = debris_rotspeed / currotvel;
			vm_vec_scale(&pi->rotvel, scale);
		}
		else
		{
			vm_vec_copy_scale(&pi->rotvel, &ship_objp->orient.vec.uvec, debris_rotspeed);
		}
	}
	else if(sip->debris_min_rotspeed >= 0.0f)
	{
		if(curspeed < sip->debris_min_rotspeed)
		{
			if(fabs(currotvel) >= 0.001f)
			{
				float scale = sip->debris_min_rotspeed / currotvel;
				vm_vec_scale(&pi->rotvel, scale);
			}
			else
			{
				vm_vec_copy_scale(&pi->rotvel, &ship_objp->orient.vec.uvec, sip->debris_min_rotspeed);
			}
		}
	}
	else if(sip->debris_max_rotspeed >= 0.0f)
	{
		curspeed = vm_vec_mag(&pi->rotvel);
		if(curspeed > sip->debris_max_rotspeed)
		{
			if(fabs(currotvel) >= 0.001f)
			{
				float scale = sip->debris_max_rotspeed / currotvel;
				vm_vec_scale(&pi->rotvel, scale);
			}
			else
			{
				vm_vec_copy_scale(&pi->rotvel, &ship_objp->orient.vec.uvec, sip->debris_max_rotspeed);
			}
		}
	}

	int ship_type = sip->class_type;
	if(ship_type > -1)
	{
		if(vm_vec_mag(&pi->vel) > Ship_types[ship_type].debris_max_speed) {
			float scale = Ship_types[ship_type].debris_max_speed / vm_vec_mag(&pi->vel);
			vm_vec_scale(&pi->vel, scale);
		}
	}

	Assert(is_valid_vec(&pi->vel));
	Assert(is_valid_vec(&pi->rotvel));
}

// ----------------------------------------------------------------------------
// uses list of model z values with constant increment to find the radius of the 
// cross section at the current model z value
static float get_model_cross_section_at_z(float z, polymodel* pm)
{
	if (pm->num_xc < 2) {
		return 0.0f;
	}

	float index, increment;
	increment = (pm->xc[pm->num_xc-1].z - pm->xc[0].z) / (float)(pm->num_xc - 1);
	index = (z - pm->xc[0].z) / increment;

	if (index < 0.5f) {
		return pm->xc[0].radius;
	} else if (index > (pm->num_xc - 1.0f - 0.5f)) {
		return pm->xc[pm->num_xc-1].radius;
	} else {
		int floor_index = (int)floor(index);
		int ceil_index  = (int)ceil(index);
		return MAX(pm->xc[ceil_index].radius, pm->xc[floor_index].radius);
	}
}

/**
 * Returns how long sound has been playing
 */
static int get_sound_time_played(sound_load_id snd_id, sound_handle handle)
{
	if (!handle.isValid() || !snd_id.isValid()) {
		return 100000;
	}

	int time_left = snd_time_remaining(handle);
	int duration = snd_get_duration(snd_id);
	
	return (duration - time_left);
}

/**
 * Sound manager for big ship sub explosions sounds.
 *
 * Forces playing of sub-explosion sounds.  Keeps track of active sounds, plays them for >= 750 ms
 * when sound has played >= 750, sound is stopped and new instance is started
 */
void do_sub_expl_sound(float radius, vec3d* sound_pos, sound_handle* handle_array)
{
	// multiplier for range (near and far distances) to apply attenuation
	float sound_range = 1.0f + 0.0043f*radius;

	int handle_index = Random::next(NUM_SUB_EXPL_HANDLES);

	auto sound_index = GameSounds::SHIP_EXPLODE_1;
	auto handle      = handle_array[handle_index];

	if (!handle.isValid()) {
		// if no handle, get one
		handle_array[handle_index] = snd_play_3d(gamesnd_get_game_sound(sound_index), sound_pos, &View_position, 0.0f,
		                                         nullptr, 0, 0.6f, SND_PRIORITY_MUST_PLAY, nullptr, sound_range);
	} else if (!snd_is_playing(handle)) {
		// if sound not playing and old, get new one
		// I don't think will happen with SND_PRIORITY_MUST_PLAY
		if (get_sound_time_played(snd_get_sound_id(handle), handle) > 400) {
			snd_stop(handle_array[handle_index]);
			handle_array[handle_index] =
			    snd_play_3d(gamesnd_get_game_sound(sound_index), sound_pos, &View_position, 0.0f, nullptr, 0, 0.6f,
			                SND_PRIORITY_MUST_PLAY, nullptr, sound_range);
		}
	} else if (get_sound_time_played(snd_get_sound_id(handle), handle) > 750) {
		handle_array[handle_index] = snd_play_3d(gamesnd_get_game_sound(sound_index), sound_pos, &View_position, 0.0f,
		                                         nullptr, 0, 0.6f, SND_PRIORITY_MUST_PLAY, nullptr, sound_range);
	}
}

/**
 * Maybe create a fireball along model clip plane also maybe plays explosion sound
 */
static void maybe_fireball_wipe(clip_ship* half_ship, sound_handle* handle_array)
{
	// maybe make fireball to cover wipe.
	if ( timestamp_elapsed(half_ship->next_fireball) ) {
		if ( half_ship->length_left > 0.2f*fl_abs(half_ship->explosion_vel) )	{
			ship_info *sip = &Ship_info[Ships[half_ship->parent_obj->instance].ship_info_index];

			if ( !sip->split_particles.isValid() ) {
				// time out forever
				half_ship->next_fireball = timestamp(-1);
				return;
			}

			polymodel* pm = model_get(sip->model_num);

			vec3d model_clip_plane_pt, orig_ship_world_center, temp;

			vm_vec_unrotate(&orig_ship_world_center, &half_ship->model_center_disp_to_orig_center, &half_ship->orient);
			vm_vec_add2(&orig_ship_world_center, &half_ship->local_pivot);

			vm_vec_make(&temp, 0.0f, 0.0f, half_ship->cur_clip_plane_pt);
			vm_vec_unrotate(&model_clip_plane_pt, &temp, &half_ship->orient);
			vm_vec_add2(&model_clip_plane_pt, &orig_ship_world_center);
			vm_vec_rand_vec_quick(&temp);
			vm_vec_scale(&temp, 0.1f*frand());
			vm_vec_add2(&model_clip_plane_pt, &temp);

			float cross_section_rad = get_model_cross_section_at_z(half_ship->cur_clip_plane_pt, pm);
			float rad = cross_section_rad;
			if (cross_section_rad < 1) {
				// changed from 0.4 & 0.6 to 0.6 & 0.9 as later 1.5 multiplier was removed
				rad = half_ship->parent_obj->radius * frand_range(0.6f, 0.9f);
			} else {
				// make fireball radius (1.5 +/- .1) * model_cross_section value
				// changed from 1.4 & 1.6 to 2.1 & 2.4 as later 1.5 multiplier was removed
				rad *= frand_range(2.1f, 2.4f);
			}
			
			rad = MIN(rad, half_ship->parent_obj->radius);
			
			if (sip->propagating_exp_particles.isValid()) {
				auto source = particle::ParticleManager::get()->createSource(sip->propagating_exp_particles);
				auto host = std::make_unique<EffectHostVector>(model_clip_plane_pt, half_ship->orient, half_ship->phys_info.vel);
				// for particle effects, we'll ignore all the special logic applied to rad and just use the raw radius; the modder can handle it using curves
				host->setRadius(cross_section_rad);
				source->setHost(std::move(host));
				source->setNormal(half_ship->orient.vec.uvec);
				source->finishCreation();
			} else {
				//defaults to 1.0 now that multiplier was applied to the static values above
				rad *= sip->prop_exp_rad_mult;

				int fireball_type = fireball_ship_explosion_type(sip);
				if(fireball_type < 0) {
					fireball_type = FIREBALL_EXPLOSION_LARGE1 + Random::next(FIREBALL_NUM_LARGE_EXPLOSIONS);
				}
				int low_res_fireballs = Bs_exp_fire_low;
				fireball_create(&model_clip_plane_pt, fireball_type, FIREBALL_LARGE_EXPLOSION, OBJ_INDEX(half_ship->parent_obj), rad, false, &half_ship->parent_obj->phys_info.vel, 0.0f, -1, nullptr, low_res_fireballs);
			}

			// start the next fireball up (3-4 per frame) + 30%
			int time_low, time_high;
			time_low = int(650 * Bs_exp_fire_time_mult);
			time_high = int(900 * Bs_exp_fire_time_mult);
			half_ship->next_fireball = timestamp_rand(time_low, time_high);

			// do sound
			do_sub_expl_sound(half_ship->parent_obj->radius, &model_clip_plane_pt, handle_array);

			// do particles

			//This does not seem right, but is current particle behaviour
			vec3d normal = vmd_x_vector;

			auto source = particle::ParticleManager::get()->createSource(sip->split_particles);

			matrix orient;
			vm_vector_2_matrix_norm(&orient, &normal);

			auto host = std::make_unique<EffectHostVector>(model_clip_plane_pt, orient, half_ship->phys_info.vel, vmd_identity_matrix, true);
			host->setRadius(half_ship->parent_obj->radius);
			source->setHost(std::move(host));
			source->setTriggerVelocity(half_ship->explosion_vel);
			source->finishCreation();

			if (sip->generic_debris_model_num >= 0) {
				// spawn a bunch of debris pieces, first determine the cross sectional average position to be the force explosion center
				vec3d local_xc_rand, local_xc_avg, xc_rand, xc_avg;
				submodel_get_cross_sectional_avg_pos(sip->model_num, -1, half_ship->cur_clip_plane_pt, &local_xc_avg);
				vm_vec_unrotate(&xc_avg, &local_xc_avg, &half_ship->orient);
				vm_vec_add2(&xc_avg, &orig_ship_world_center);
				float num_debris = sip->generic_debris_spew_num * (Detail.num_small_debris / 4.0f);
				for (int i = 0; i < num_debris; i++) {
					// then get random positions on the cross section and spawn the pieces there
					submodel_get_cross_sectional_random_pos(sip->model_num, -1, half_ship->cur_clip_plane_pt, &local_xc_rand);
					vm_vec_unrotate(&xc_rand, &local_xc_rand, &half_ship->orient);
					vm_vec_add2(&xc_rand, &orig_ship_world_center);
					debris_create(half_ship->parent_obj, sip->generic_debris_model_num, -1, &xc_rand, &xc_avg, 0, frand() * half_ship->parent_obj->radius / 100);
				}
			}

		} else {
			// time out forever
			half_ship->next_fireball = timestamp(-1);
		}
	}
}

void big_explosion_flash(float);

/**
 * Returns 1 when explosion is done
 */
int shipfx_large_blowup_do_frame(ship *shipp, float frametime)
{
	Assert( shipp->large_ship_blowup_index > -1 );
	Assert( shipp->large_ship_blowup_index < (int)Split_ships.size() );

	split_ship *the_split_ship = &Split_ships[shipp->large_ship_blowup_index];
	Assert( the_split_ship->used );		// Get John

	// Do fireballs, particles, shockwave here
	// Note parent ship is still valid, vel and pos updated in obj_move_all

	if ( timestamp_elapsed(the_split_ship->explosion_flash_timestamp) ) {
		if ( !the_split_ship->explosion_flash_started ) {
			object* objp = &Objects[shipp->objnum];
			if (objp->flags[Object::Object_Flags::Was_rendered]) {
				float excess_dist = (Player_obj == nullptr) ? 0.0f : vm_vec_dist(&Player_obj->pos, &objp->pos) - 2.0f*objp->radius - Player_obj->radius;
				float intensity = 1.0f - 0.1f*excess_dist / objp->radius;

				if (intensity > 1) {
					intensity = 1.0f;
				}

				if (intensity > 0.1f && Ship_info[shipp->ship_info_index].flags[Ship::Info_Flags::Flash]) {
					big_explosion_flash(intensity);
				}
			}
			the_split_ship->explosion_flash_started = 1;
		}
	}
	physics_sim(&the_split_ship->front_ship.local_pivot, &the_split_ship->front_ship.orient, &the_split_ship->front_ship.phys_info, &The_mission.gravity, frametime);
	physics_sim(&the_split_ship->back_ship.local_pivot,  &the_split_ship->back_ship.orient,  &the_split_ship->back_ship.phys_info, &The_mission.gravity, frametime);
	the_split_ship->front_ship.length_left -= the_split_ship->front_ship.explosion_vel*frametime;
	the_split_ship->back_ship.length_left  += the_split_ship->back_ship.explosion_vel *frametime;
	the_split_ship->front_ship.cur_clip_plane_pt += the_split_ship->front_ship.explosion_vel*frametime;
	the_split_ship->back_ship.cur_clip_plane_pt  += the_split_ship->back_ship.explosion_vel *frametime;

	float length_left = MAX( the_split_ship->front_ship.length_left, the_split_ship->back_ship.length_left );

	if ( length_left < 0 )	{
		the_split_ship->used = 0;
		return 1;
	}

	maybe_fireball_wipe(&the_split_ship->front_ship, the_split_ship->sound_handles.data());
	maybe_fireball_wipe(&the_split_ship->back_ship, the_split_ship->sound_handles.data());
	return 0;
}

void shipfx_large_blowup_queue_render(model_draw_list *scene, ship* shipp)
{
	Assert( shipp->large_ship_blowup_index > -1 );
	Assert( shipp->large_ship_blowup_index < (int)Split_ships.size() );

	split_ship *the_split_ship = &Split_ships[shipp->large_ship_blowup_index];
	Assert( the_split_ship->used );		// Get John

	if (the_split_ship->front_ship.length_left > 0) {
		shipfx_queue_render_ship_halves_and_debris(scene, &the_split_ship->front_ship,shipp);
	}

	if (the_split_ship->back_ship.length_left > 0) {
		shipfx_queue_render_ship_halves_and_debris(scene, &the_split_ship->back_ship,shipp);
	}
}

void shipfx_shadow_render_blowup(shadow_render_list* shadow_list, ship* shipp)
{
	Assert(shipp->large_ship_blowup_index > -1);
	Assert(shipp->large_ship_blowup_index < (int)Split_ships.size());

	split_ship* the_split_ship = &Split_ships[shipp->large_ship_blowup_index];
	Assert(the_split_ship->used);

	auto pmi = model_get_instance(shipp->model_instance_num);
	auto pm = model_get(pmi->model_num);

	for (int half_idx = 0; half_idx < 2; half_idx++) {
		clip_ship* half = (half_idx == 0) ? &the_split_ship->front_ship : &the_split_ship->back_ship;
		if (half->length_left <= 0) continue;

		vec3d clip_plane_norm, orig_ship_world_center, model_clip_plane_pt;
		vm_vec_unrotate(&clip_plane_norm, &half->clip_plane_norm, &half->orient);
		vm_vec_unrotate(&orig_ship_world_center, &half->model_center_disp_to_orig_center, &half->orient);
		vm_vec_add2(&orig_ship_world_center, &half->local_pivot);

		vec3d temp;
		vm_vec_make(&temp, 0.0f, 0.0f, half->cur_clip_plane_pt);
		vm_vec_unrotate(&model_clip_plane_pt, &temp, &half->orient);
		vm_vec_add2(&model_clip_plane_pt, &orig_ship_world_center);

		shadow_render_list::clip_plane_info clip;
		clip.normal = clip_plane_norm;
		clip.position = model_clip_plane_pt;

		shadow_render_list::add_model_draws(shadow_list, pm, pmi, shipp->objnum, &half->local_pivot, &half->orient, &clip);
	}
}

// ================== DO THE ELECTRIC ARCING STUFF =====================
// Creates any new ones, moves old ones.

const float MAX_ARC_LENGTH_PERCENTAGE = 0.25f;

const float MAX_EMP_ARC_TIMESTAMP = 150.0f;

void shipfx_do_lightning_arcs_frame( ship *shipp )
{
	object *obj = &Objects[shipp->objnum];
	ship_info* sip = &Ship_info[shipp->ship_info_index];
	int model_num = sip->model_num;
	polymodel* pm = model_get(model_num);

	// first do any passive ship arcs, separate from damage or emp arcs
	for (int passive_arc_info_idx = 0; passive_arc_info_idx < (int)sip->ship_passive_arcs.size(); passive_arc_info_idx++) {
		if (!shipp->flags[Ship::Ship_Flags::No_passive_lightning] && timestamp_elapsed(shipp->passive_arc_next_times[passive_arc_info_idx])) {

			ship_passive_arc_info* arc_info = &sip->ship_passive_arcs[passive_arc_info_idx];

			// find the specified submodels involved, if necessary
			if (arc_info->submodels.first < 0 || arc_info->submodels.second < 0) {
				for (int i = 0; i < pm->n_models; i++) {
					if (!stricmp(pm->submodel[i].name, arc_info->submodel_strings.first.c_str()))
						arc_info->submodels.first = i;
					if (!stricmp(pm->submodel[i].name, arc_info->submodel_strings.second.c_str()))
						arc_info->submodels.second = i;
				}
			}
			int submodel_1 = arc_info->submodels.first;
			int submodel_2 = arc_info->submodels.second;

			// see if these submodels are also subsystems, and dont draw if its destroyed
			bool skip = false;
			for (ship_subsys* pss = GET_FIRST(&shipp->subsys_list); pss != END_OF_LIST(&shipp->subsys_list); pss = GET_NEXT(pss)) {
				if (pss->system_info->subobj_num == submodel_1 && pss->max_hits > 0 && pss->current_hits <= 0) {
					skip = true;
					break;
				} else if (pss->system_info->subobj_num == submodel_2 && pss->max_hits > 0 && pss->current_hits <= 0) {
					skip = true;
					break;
				}
			}
			if (skip) continue;

			if (submodel_1 >= 0 && submodel_2 >= 0) {
				// spawn the arc in the first unused slot, or in a new slot if there are no unused ones
				auto arc = ship_find_or_create_electrical_arc_slot(shipp, shipp->electrical_arcs.size() >= MAX_ARC_EFFECTS);
				if (arc) {
					arc->timestamp = _timestamp(fl2i(arc_info->duration * MILLISECONDS_PER_SECOND));

					vec3d v1, v2, offset;
					// subtract away the submodel's offset, since these positions were in frame of ref of the whole ship
					model_find_submodel_offset(&offset, pm, submodel_1);
					v1 = arc_info->pos.first - offset;
					model_find_submodel_offset(&offset, pm, submodel_2);
					v2 = arc_info->pos.second - offset;

					model_instance_local_to_global_point(&v1, &v1, shipp->model_instance_num, submodel_1, &vmd_identity_matrix, &vmd_zero_vector);
					arc->endpoint_1 = v1;
					model_instance_local_to_global_point(&v2, &v2, shipp->model_instance_num, submodel_2, &vmd_identity_matrix, &vmd_zero_vector);
					arc->endpoint_2 = v2;

					//Set the arc colors
					arc->primary_color_1 = arc_info->primary_color_1;
					arc->primary_color_2 = arc_info->primary_color_2;
					arc->secondary_color = arc_info->secondary_color;

					arc->type = MARC_TYPE_SHIP;

					if (arc_info->width > 0.0f) {
						arc->width = arc_info->width;
					} else {
						// same width as other arc types in model_render_add_lightning
						// try and scale the size a bit so that it looks equally well on smaller vessels
						arc->width = Arc_width_default_damage;
						if (pm->rad < Arc_width_no_multiply_over_radius_damage) {
							arc->width *= (pm->rad * Arc_width_radius_multiplier_damage);

							if (arc->width < Arc_width_minimum_damage) {
								arc->width = Arc_width_minimum_damage;
							}
						}
					}

					arc->segment_depth = 4;	// previously hard-coded in interp_generate_arc_segment()

					arc->persistent_arc_points.reset();	// by default, no persistent points

					shipp->passive_arc_next_times[passive_arc_info_idx] = _timestamp(fl2i(arc_info->frequency * MILLISECONDS_PER_SECOND));
				}
			}
		}
	}

	// now handle damage/emp arcs
	int should_arc = 1;
	int disrupted_arc=0;

	float damage = get_hull_pct(obj);	

	if (damage < 0) {
		damage = 0.0f;
	}

	// don't draw an arc based on damage
	if ( damage > 0.30f )	{
		// Don't do spark.
		should_arc = 0;
	}

	// SUSHI: If the lightning type is NONE, we can skip this
	if (Ship_info[shipp->ship_info_index].damage_lightning_type == SLT_NONE)
		should_arc = 0;

	// we should draw an arc
	if( shipp->emp_intensity > 0.0f){
		should_arc = 1;
	}

	if ((ship_subsys_disrupted(shipp,SUBSYSTEM_ENGINE)) ||
		(ship_subsys_disrupted(shipp,SUBSYSTEM_WEAPONS)) || 
		(ship_subsys_disrupted(shipp,SUBSYSTEM_SENSORS)) )
	{
		disrupted_arc=1;
		should_arc=1;
	}

	// Kill off old sparks
	for (auto &arc: shipp->electrical_arcs) {
		if (arc.timestamp.isValid() && timestamp_elapsed(arc.timestamp)) {
			arc.timestamp = TIMESTAMP::invalid();
		}
	}

	// if we shouldn't draw an arc, return
	if(!should_arc){
		return;
	}

	if (!shipp->arc_next_time.isValid()) {
		// start the next fireball up in the next 10 seconds or so... 
		int freq;
		
		// if the emp effect is active or its disrupted
		if((shipp->emp_intensity > 0.0f) || (disrupted_arc)){
			freq = fl2i(MAX_EMP_ARC_TIMESTAMP);
		}
		// otherwise if we're arcing based upon damage
		else {
			freq = fl2i((damage+0.1f)*5000.0f);
		}

		// set the next arc time
		shipp->arc_next_time = _timestamp_rand(freq*2,freq*4);
	}

	if ( timestamp_elapsed(shipp->arc_next_time) )	{

		shipp->arc_next_time = TIMESTAMP::invalid();		// invalid, so it gets restarted next frame

		int n_arcs = Random::next(1, 3);

		vec3d v1 = submodel_get_random_point(model_num, -1);
		vec3d v2 = submodel_get_random_point(model_num, -1);
		vec3d v3 = submodel_get_random_point(model_num, -1);
		vec3d v4 = submodel_get_random_point(model_num, -1);

		// For large ships, cap the length to be 25% of max radius
		if ( obj->radius > 200.0f )	{
			float max_dist = obj->radius * MAX_ARC_LENGTH_PERCENTAGE;
			
			vec3d tmp;
			float d;

			// Cap arc 2->1
			vm_vec_sub( &tmp, &v1, &v2 );
			d = vm_vec_mag_quick( &tmp );
			if ( d > max_dist )	{
				vm_vec_scale_add( &v1, &v2, &tmp, max_dist / d );
			}

			// Cap arc 2->3
			vm_vec_sub( &tmp, &v3, &v2 );
			d = vm_vec_mag_quick( &tmp );
			if ( d > max_dist )	{
				vm_vec_scale_add( &v3, &v2, &tmp, max_dist / d );
			}


			// Cap arc 2->4
			vm_vec_sub( &tmp, &v4, &v2 );
			d = vm_vec_mag_quick( &tmp );
			if ( d > max_dist )	{
				vm_vec_scale_add( &v4, &v2, &tmp, max_dist / d );
			}
			
		}
		
		float factor = 1.0f + 0.0025f*obj->radius;
		int a = (int) (factor*100.0f);
		int b = (int) (factor*1000.0f);
		int lifetime = Random::next(a, b);

		// Create the arc effects
		auto num_damage_arcs = std::count_if(shipp->electrical_arcs.begin(), shipp->electrical_arcs.end(), [](const ship_electrical_arc &arc) {
			return arc.timestamp.isValid() && (arc.type == MARC_TYPE_DAMAGED || arc.type == MARC_TYPE_EMP);
		});
		for (int n = 0; n < n_arcs && num_damage_arcs < MAX_SHIP_DAMAGE_ARCS; n++) {
			auto arc = ship_find_or_create_electrical_arc_slot(shipp, false);
			if (arc) {
				arc->timestamp = _timestamp(lifetime);	// live up to a second

				switch( n )	{
				case 0:
					arc->endpoint_1 = v1;
					arc->endpoint_2 = v2;
					break;
				case 1:
					arc->endpoint_1 = v2;
					arc->endpoint_2 = v3;
					break;
				case 2:
					arc->endpoint_1 = v2;
					arc->endpoint_2 = v4;
					break;

				default:
					Assertion(false, "Unhandled case %d for electrical arc creation in shipfx_do_lightning_arcs_frame()!", n);
				}

				// determine what kind of arc to create
				if((shipp->emp_intensity > 0.0f) || (disrupted_arc)){
					arc->type = MARC_TYPE_EMP;
				} else {
					arc->type = MARC_TYPE_DAMAGED;
				}

				arc->segment_depth = 4;	// previously hard-coded in interp_generate_arc_segment()

				arc->persistent_arc_points.reset();	// by default, no persistent points

				num_damage_arcs++;
			}
		}

		// rotate v2 out of local coordinates into world.
		// Use v2 since it is used in every bolt.  See above switch().
		vec3d snd_pos;
		vm_vec_unrotate(&snd_pos, &v2, &obj->orient);
		vm_vec_add2(&snd_pos, &obj->pos );

		//Play a sound effect
		if ( lifetime > 750 )	{
			// 1.00 second effect
			snd_play_3d( gamesnd_get_game_sound(GameSounds::DEBRIS_ARC_05), &snd_pos, &View_position, obj->radius );
		} else if ( lifetime >  500 )	{
			// 0.75 second effect
			snd_play_3d( gamesnd_get_game_sound(GameSounds::DEBRIS_ARC_04), &snd_pos, &View_position, obj->radius );
		} else if ( lifetime >  250 )	{
			// 0.50 second effect
			snd_play_3d( gamesnd_get_game_sound(GameSounds::DEBRIS_ARC_03), &snd_pos, &View_position, obj->radius );
		} else if ( lifetime >  100 )	{
			// 0.25 second effect
			snd_play_3d( gamesnd_get_game_sound(GameSounds::DEBRIS_ARC_02), &snd_pos, &View_position, obj->radius );
		} else {
			// 0.10 second effect
			snd_play_3d( gamesnd_get_game_sound(GameSounds::DEBRIS_ARC_01), &snd_pos, &View_position, obj->radius );
		}
	}

	// maybe move arc points around
	for (auto &arc: shipp->electrical_arcs)	{
		//Only move arc points around for Damaged or EMP type arcs
		if (((arc.type == MARC_TYPE_DAMAGED) || (arc.type == MARC_TYPE_EMP)) && arc.timestamp.isValid()) {
			if (!timestamp_elapsed(arc.timestamp)) {
				// Maybe move a vertex....  20% of the time maybe?
				int mr = Random::next();
				if ( mr < Random::MAX_VALUE/5 )	{
					vec3d v1 = submodel_get_random_point(model_num, -1);

					vec3d static_one;

					if ( mr % 2 )	{
						static_one = arc.endpoint_1;
					} else {
						static_one = arc.endpoint_2;
					}

					// For large ships, cap the length to be 25% of max radius
					if ( obj->radius > 200.0f )	{
						float max_dist = obj->radius * MAX_ARC_LENGTH_PERCENTAGE;
						
						vec3d tmp;
						float d;

						// Cap arc 2->1
						vm_vec_sub( &tmp, &v1, &static_one );
						d = vm_vec_mag_quick( &tmp );
						if ( d > max_dist )	{
							vm_vec_scale_add( &v1, &static_one, &tmp, max_dist / d );
						}
					}

					if (mr % 2 == 0)
						arc.endpoint_1 = v1;
					else
						arc.endpoint_2 = v1;
				}
			}
		}
	}
}

int l_cruiser_count = 1;
int l_big_count = 2;
int l_huge_count = 3;
float l_max_radius = 3000.0f;
void shipfx_do_lightning_frame( ship * /*shipp*/ )
{
	/*
	ship_info *sip;
	object *objp;
	int stamp, count;
	vec3d v1, v2, n1, n2, temp, temp2;
	bolt_info binfo;

	// sanity checks
	Assert(shipp != NULL);
	if(shipp == NULL){
		return;
	}
	Assert(shipp->ship_info_index >= 0);
	if(shipp->ship_info_index < 0){
		return;
	}
	Assert(shipp->objnum >= 0);
	if(shipp->objnum < 0){
		return;
	}

	// get some pointers
	sip = &Ship_info[shipp->ship_info_index];
	objp = &Objects[shipp->objnum];

	// if this is not a nebula mission, don't do anything
	if(!(The_mission.flags[Mission::Mission_Flags::Fullneb])){
		shipp->lightning_stamp = -1;
		return;
	}

	// if this not a cruiser or big ship
	if(!((sip->flags[Ship::Info_Flags::Cruiser]) || (sip->is_big_ship()) || (sip->is_huge_ship()))){
		shipp->lightning_stamp = -1;
		return;
	}

	// determine stamp and count values
	if(sip->flags[Ship::Info_Flags::Cruiser]){
		stamp = (int)((float)(Nebl_cruiser_min + ((Nebl_cruiser_max - Nebl_cruiser_min) * Nebl_intensity)) * frand_range(0.8f, 1.1f));
		count = l_cruiser_count;
	}
	else {
		if(sip->is_huge_ship()){
			stamp = (int)((float)(Nebl_supercap_min + ((Nebl_supercap_max - Nebl_supercap_min) * Nebl_intensity)) * frand_range(0.8f, 1.1f));
			count = l_huge_count;
		} else {
			stamp = (int)((float)(Nebl_cap_min + ((Nebl_cap_max - Nebl_cap_min) * Nebl_intensity)) * frand_range(0.8f, 1.1f));
			count = l_big_count;
		}
	}

	// if his timestamp is unset
	if(shipp->lightning_stamp == -1){
		shipp->lightning_stamp = timestamp(stamp);
		return;
	}
	// if his timestamp is currently unelapsed
	if(!timestamp_elapsed(shipp->lightning_stamp)){
		return;
	}

	mprintf(("SHIP BOLT\n"));

	// restamp him first
	shipp->lightning_stamp = timestamp(stamp);

	// ah, now we can create some lightning bolts
	count = Random::next(count+1);
	while(count > 0){
		// get 2 points on the hull of the ship
		v1 = submodel_get_random_point(shipp->modelnum, 0);
		v2 = submodel_get_random_point(shipp->modelnum, 0);

		// make up to 2 bolts
		if(objp->radius > l_max_radius){
			vm_vec_scale_add(&temp2, &v1, &n1, l_max_radius);
		} else {
			vm_vec_scale_add(&temp2, &v1, &n1, objp->radius);
		}
		vm_vec_unrotate(&temp, &temp2, &objp->orient);
		vm_vec_add2(&temp, &objp->pos);
		vm_vec_unrotate(&temp2, &v1, &objp->orient);
		vm_vec_add2(&temp2, &objp->pos);

		// create the bolt
		binfo.start = temp;
		binfo.strike = temp2;
		binfo.num_strikes = 3;
		binfo.noise = 0.045f;
		binfo.life = 375;
		binfo.delay = Random::next(1600+1);
		nebl_bolt(&binfo);
		count--;

		// done
		if(count <= 0){
			break;
		}

		// one more
		if(objp->radius > l_max_radius){
			vm_vec_scale_add(&temp2, &v2, &n2, l_max_radius);
		} else {
			vm_vec_scale_add(&temp2, &v2, &n2, objp->radius);
		}
		vm_vec_unrotate(&temp, &temp2, &objp->orient);
		vm_vec_add2(&temp, &objp->pos);
		vm_vec_unrotate(&temp2, &v2, &objp->orient);
		vm_vec_add2(&temp2, &objp->pos);

		// create the bolt
		binfo.start = temp;
		binfo.strike = temp2;
		binfo.num_strikes = 3;
		binfo.noise = 0.045f;
		binfo.life = 375;
		binfo.delay = Random::next(1600+1);
		nebl_bolt(&binfo);
		count--;
	}
	*/
}

/**
 * Do all shockwaves for a ship blowing up
 */
void shipfx_do_shockwave_stuff(ship *shipp, shockwave_create_info *sci)
{
	ship_info *sip;
	object *objp;
	polymodel *pm;
	vec3d temp, dir, shockwave_pos;
	vec3d head = vmd_zero_vector;
	vec3d tail = vmd_zero_vector;	
	float step, cur;
	int idx;

	// sanity checks
	Assert(shipp != NULL);
	if(shipp == NULL){
		return;
	} 
	Assert(shipp->ship_info_index >= 0);
	if(shipp->ship_info_index < 0){
		return;
	}	
	Assert(shipp->objnum >= 0);
	if(shipp->objnum < 0){
		return;
	}
	Assert(sci != NULL);
	if (sci == NULL) {
		return;
	}

	// get some pointers
	sip = &Ship_info[shipp->ship_info_index];
	objp = &Objects[shipp->objnum];	

	if(sip->shockwave_count <= 0){
		return;
	}

	// get vectors at the head and tail of the object, dead center		
	pm = model_get(sip->model_num);
	if(pm == NULL){
		return;
	}
	head.xyz.x = pm->submodel[0].offset.xyz.x;
	head.xyz.y = pm->submodel[0].offset.xyz.y;
	head.xyz.z = pm->maxs.xyz.z;

	tail.xyz.x = pm->submodel[0].offset.xyz.x;
	tail.xyz.y = pm->submodel[0].offset.xyz.y;
	tail.xyz.z = pm->mins.xyz.z;

	// transform the vectors into world coords
	vm_vec_unrotate(&temp, &head, &objp->orient);
	vm_vec_add(&head, &temp, &objp->pos);
	vm_vec_unrotate(&temp, &tail, &objp->orient);
	vm_vec_add(&tail, &temp, &objp->pos);

	// now create as many shockwaves as needed
	vm_vec_sub(&dir, &head, &tail);
	step = 1.0f / ((float)sip->shockwave_count + 1.0f);
	cur = step;
	for(idx=0; idx<sip->shockwave_count; idx++){
		// get the shockwave position		
		temp = dir;
		vm_vec_scale(&temp, cur);
		vm_vec_add(&shockwave_pos, &tail, &temp);

		// if knossos device, make shockwave in center
		if (Ship_info[shipp->ship_info_index].flags[Ship::Info_Flags::Knossos_device]) {
			shockwave_pos = Objects[shipp->objnum].pos;
		}

		// create the shockwave
		shockwave_create_info sci2 = *sci;
		sci2.blast = (sci->blast / (float)sip->shockwave_count) * frand_range(0.75f, 1.25f);
		sci2.damage = (sci->damage / (float)sip->shockwave_count) * frand_range(0.75f, 1.25f);
		sci2.speed = sci->speed * frand_range(0.75f, 1.25f);
		sci2.rot_angles.p = frand_range(0.0f, 1.99f*PI);
		sci2.rot_angles.b = frand_range(0.0f, 1.99f*PI);
		sci2.rot_angles.h = frand_range(0.0f, 1.99f*PI);

		shockwave_create(shipp->objnum, &shockwave_pos, &sci2, SW_SHIP_DEATH, Random::next(350+1));
		
		// next shockwave
		cur += step;
	}
}

extern int model_should_render_engine_glow(int objnum, int bank_obj);
int Wash_on = 1;
DCF_BOOL(engine_wash, Wash_on)
#define ENGINE_WASH_CHECK_INTERVAL		250	// (4x sec)

/**
 * Do engine wash effect for ship
 *
 * Assumes length of engine wash is greater than radius of engine wash hemisphere
 */
void engine_wash_ship_process(ship *shipp)
{
	int idx, j;		
	object *objp, *max_ship_intensity_objp;
	int started_with_no_wash = shipp->wash_intensity <= 0 ? 1 : 0;

	if (!Wash_on) {
		return;
	}

	Assert(shipp != NULL);
	Assert(shipp->objnum >= 0);
	objp = &Objects[shipp->objnum];
	ship_obj *so;

	float dist_sqr, inset_depth, dot_to_ship, max_ship_intensity;
	float max_wash_dist, half_angle, radius_mult;

	// if this is not a fighter or bomber, we don't care
	if ((objp->type != OBJ_SHIP) || !(Ship_info[shipp->ship_info_index].is_fighter_bomber()) ) {
		return;
	}

	// is it time to check for engine wash 
	int time_to_next_hit = timestamp_until(shipp->wash_timestamp);
	if (time_to_next_hit <= 0) {
		if (time_to_next_hit < -ENGINE_WASH_CHECK_INTERVAL) {
			time_to_next_hit = 0;
		}

		// keep interval constant independent of framerate
		shipp->wash_timestamp = timestamp(ENGINE_WASH_CHECK_INTERVAL + time_to_next_hit);

		// initialize wash params
		shipp->wash_intensity = 0.0f;
		vm_vec_zero(&shipp->wash_rot_axis);
		max_ship_intensity_objp = NULL;
		max_ship_intensity = 0;
	} else {
		return;
	}

	// only do damage if we're within half of the max wash distance
	int do_damage = 0;

	// go thru Ship_used_list and check if we're in wash from CAP or SUPERCAP (SIF_HUGE)
	for (so = GET_FIRST(&Ship_obj_list); so != END_OF_LIST(&Ship_obj_list); so = GET_NEXT(so)) {
		if (so->objnum < 0) {
			continue;
		}

		object *wash_objp = &Objects[so->objnum];
		if (wash_objp->flags[Object::Object_Flags::Should_be_dead])
			continue;

		if (!wash_objp || (wash_objp->instance < 0) || (wash_objp->type != OBJ_SHIP)) {
			continue;
		}

		ship *wash_shipp = &Ships[wash_objp->instance];
		ship_info *wash_sip = &Ship_info[wash_shipp->ship_info_index];

		// don't do small ships
        if (wash_sip->is_small_ship()) {
            continue;
        }

		auto pm = model_get(wash_sip->model_num);
		auto pmi = model_get_instance(wash_shipp->model_instance_num);
		float ship_intensity = 0;

		// if engines disabled, no engine wash
		if (ship_subsystems_blown(wash_shipp, SUBSYSTEM_ENGINE)) {
			continue;
		}

		float	speed_scale;
		if (wash_objp->phys_info.speed > 20.0f)
			speed_scale = 1.0f;
		else
			speed_scale = wash_objp->phys_info.speed/20.0f;

		for (idx = 0; idx < pm->n_thrusters; idx++) {
			thruster_bank *bank = &pm->thrusters[idx];
			vec3d submodel_static_offset; // The associated submodel's static offset in the ship's frame of reference
			bool submodel_rotation = false;

			// make sure this engine is functional before we try to process a wash from it
			if ( !model_should_render_engine_glow(OBJ_INDEX(wash_objp), bank->obj_num) ) {
				continue;
			}

			// check if thruster bank has engine wash
			if (bank->wash_info_pointer == NULL) {
				// if huge, give default engine wash
				if ((wash_sip->is_huge_ship()) && !Engine_wash_info.empty()) {
					bank->wash_info_pointer = &Engine_wash_info[0];
					nprintf(("wash", "Adding default engine wash to ship %s", wash_sip->name));
				} else {
					continue;
				}
			}

			engine_wash_info *ewp = bank->wash_info_pointer;
			half_angle = ewp->angle;
			radius_mult = ewp->radius_mult;
			float wash_intensity;
			if (Use_engine_wash_intensity) {
				wash_intensity = ewp->intensity;
			} else {
				wash_intensity = 1.0f;
			}
			


			// If bank is attached to a submodel, prepare to account for rotations
			//
			// TODO: This won't work in the ship lab, because the lab code doesn't
			// set the the necessary submodel instance info needed here. The second
			// condition is thus a hack to disable the feature while in the lab, and
			// can be removed if the lab is re-structured accordingly. -zookeeper
			if ( bank->submodel_num >= 0 && pm->submodel[bank->submodel_num].flags[Model::Submodel_flags::Can_move] && (gameseq_get_state_idx(GS_STATE_LAB) == -1) ) {
				model_find_submodel_offset(&submodel_static_offset, pm, bank->submodel_num);

				submodel_rotation = true;
			}

			for (j=0; j<bank->num_points; j++) {
				vec3d world_thruster_pos, world_thruster_norm, apex, thruster_to_ship, apex_to_ship, temp;
				vec3d loc_pos = bank->points[j].pnt;
				vec3d loc_norm = bank->points[j].norm;

				if ( submodel_rotation ) {
					vm_vec_sub(&loc_pos, &bank->points[j].pnt, &submodel_static_offset);

					// Gets the final offset and normal in the ship's frame of reference
					temp = loc_pos;
					model_instance_local_to_global_point_dir(&loc_pos, &loc_norm, &temp, &loc_norm, pm, pmi, bank->submodel_num);
				}

				// get world pos of thruster
				vm_vec_unrotate(&world_thruster_pos, &loc_pos, &wash_objp->orient);
				vm_vec_add2(&world_thruster_pos, &wash_objp->pos);
				
				// get world norm of thruster;
				vm_vec_unrotate(&world_thruster_norm, &loc_norm, &wash_objp->orient);

				// get vector from thruster to ship
				vm_vec_sub(&thruster_to_ship, &objp->pos, &world_thruster_pos);

				// check if on back side of thruster
				dot_to_ship = vm_vec_dot(&thruster_to_ship, &world_thruster_norm);
				if (dot_to_ship > 0) {

					// get max wash distance
					max_wash_dist = MAX(ewp->length, bank->points[j].radius * ewp->radius_mult);

					// check if within dist range
					dist_sqr = vm_vec_mag_squared(&thruster_to_ship);
					if (dist_sqr < max_wash_dist*max_wash_dist) {

						// check if inside the sphere
						if ( dist_sqr < ((radius_mult * radius_mult) * (bank->points[j].radius * bank->points[j].radius)) ) {
							vm_vec_cross(&temp, &world_thruster_norm, &thruster_to_ship);
							vm_vec_scale_add2(&shipp->wash_rot_axis, &temp, dot_to_ship / dist_sqr);
							ship_intensity += (1.0f - dist_sqr / (max_wash_dist*max_wash_dist)) * wash_intensity;
							if (!do_damage) {
								if (dist_sqr < 0.25 * max_wash_dist * max_wash_dist) {
									do_damage = 1;
								}
							}
						} else {
							// check if inside cone - first fine apex of cone
							inset_depth = (bank->points[j].radius / fl_tan(half_angle));
							vm_vec_scale_add(&apex, &world_thruster_pos, &world_thruster_norm, -inset_depth);
							vm_vec_sub(&apex_to_ship, &objp->pos, &apex);
							vm_vec_normalize(&apex_to_ship);

							// check if inside cone angle
							if (vm_vec_dot(&apex_to_ship, &world_thruster_norm) > cosf(half_angle)) {
								vm_vec_cross(&temp, &world_thruster_norm, &thruster_to_ship);
								vm_vec_scale_add2(&shipp->wash_rot_axis, &temp, dot_to_ship / dist_sqr);
								ship_intensity += (1.0f - dist_sqr / (max_wash_dist*max_wash_dist)) * wash_intensity;
								if (!do_damage) {
									if (dist_sqr < 0.25 * max_wash_dist * max_wash_dist) {
										do_damage = 1;
									}
								}
							}
						}
					}
				}
			}
		}

		shipp->wash_intensity += ship_intensity * speed_scale;

		if (ship_intensity > max_ship_intensity) {
			max_ship_intensity = ship_intensity;
			max_ship_intensity_objp = wash_objp;
		}
	}

	// apply damage at rate of 1%/sec
	if (shipp->wash_intensity > 0) {
		Assert(max_ship_intensity_objp != NULL);

		nprintf(("wash", "Wash intensity %.2f\n", shipp->wash_intensity));

		float damage;
		if (!do_damage) {
			damage = 0;
		} else {
			damage = (0.001f * 0.003f * ENGINE_WASH_CHECK_INTERVAL * shipp->ship_max_hull_strength * shipp->wash_intensity);
		}

		ship_apply_wash_damage(objp, max_ship_intensity_objp, damage);

		// if we had no wash before now, add the wash object sound
		if(started_with_no_wash){
			if(shipp != Player_ship){
				obj_snd_assign(shipp->objnum, GameSounds::ENGINE_WASH, &vmd_zero_vector, OS_MAIN);
			} else {				
				Player_engine_wash_loop = snd_play_looping( gamesnd_get_game_sound(GameSounds::ENGINE_WASH), 0.0f , -1, -1, 1.0f);
			}
		}
	} 
	// if we've got no wash, kill any wash object sounds from this guy
	else {
		if(shipp != Player_ship){
			obj_snd_delete_type(shipp->objnum, GameSounds::ENGINE_WASH);
		} else {
			snd_stop(Player_engine_wash_loop);
			Player_engine_wash_loop = sound_handle::invalid();
		}
	}
}

/**
 * Engine wash level init
 */
void shipfx_engine_wash_level_init() { Player_engine_wash_loop = sound_handle::invalid(); }

/**
 * Pause engine wash sounds
 */
void shipfx_stop_engine_wash_sound()
{
	if (Player_engine_wash_loop.isValid()) {
		snd_stop(Player_engine_wash_loop);
		Player_engine_wash_loop = sound_handle::invalid();
	}
}


WarpParams::WarpParams()
{
	anim[0] = '\0';
}

bool WarpParams::operator==(const WarpParams &other)
{
	return direction == other.direction
		&& strcmp(anim, other.anim) == 0
		&& radius == other.radius
		&& snd_start == other.snd_start
		&& snd_end == other.snd_end
		&& speed == other.speed
		&& time == other.time
		&& accel_exp == other.accel_exp
		&& warp_type == other.warp_type
		&& supercap_warp_physics == other.supercap_warp_physics
		&& warpout_engage_time == other.warpout_engage_time
		&& warpout_player_speed == other.warpout_player_speed;
}

bool WarpParams::operator!=(const WarpParams &other)
{
	return !(operator==(other));
}

SCP_vector<WarpParams> Warp_params;

int find_or_add_warp_params(const WarpParams &params)
{
	// see if these parameters already exist
	auto ii = std::find(Warp_params.begin(), Warp_params.end(), params);
	if (ii != Warp_params.end())
		return (int) (ii - Warp_params.begin());

	// these are unique, so add them
	Warp_params.push_back(params);
	return (int) (Warp_params.size() - 1);
}


const char *Warp_types[] = {
	"Default",
	"Knossos",
	"Babylon5",
	"Galactica",
	"Homeworld",
	"Hyperspace",
	"FSO::Alcubierre",
};

int Num_warp_types = sizeof(Warp_types) / sizeof(char*);

int warptype_match(const char *p)
{
	// The FRED list displays the native effect, but the legacy "type:" field
	// must not reserve its label. Only "native type:" selects the new behavior.
	for (int i = 0; i < Num_warp_types; ++i) {
		if (i != WT_ALCUBIERRE && !stricmp(Warp_types[i], p)) {
			return i;
		}
	}

	return -1;
}

struct AlcubierreTransit;

class WE_Alcubierre final : public WarpEffect
{
	struct TransitMember {
		object_h handle;
		bool physics;
		bool collides;
		vec3d pre_collision_pose{};
		vec3d sweep_start{};
		matrix sweep_orientation{};
		bool has_sweep = false;
	};

	SCP_vector<TransitMember> members;
	vec3d center_offset = vmd_zero_vector; // assembly centre minus object position, world axes
	int transit_id = 0;
	double elapsed = 0.0;
	bool active = false;
	bool moving = false;
	bool noninteractive = false;

	bool captureMembers(object* objp);
	void releaseMembers();
	bool membersStillDocked(const object* root) const;
	void applyPose(AlcubierreTransit& transit, double time, bool record_sweep = false);
	vec3d center() const;

public:
	using WarpEffect::WarpEffect;
	int warpStart() override;
	int warpFrame(float frametime) override;
	int warpEnd() override;
	void warpAbort() override;
	bool isAlcubierre() const override { return true; }
	bool clipsAtPortal() const override { return false; }
	int getWarpPosition(vec3d* output) const override;
	int transitId() const { return transit_id; }
	void setInterceptPose(AlcubierreTransit& transit, double time);
	void snapshotCollisionPoses();
	void clearSweep();
	void preserveCollisionResponse(const object* impacted);
};

const WarpParams& shipfx_runtime_warp_params(const WarpParams& authored, bool multiplayer)
{
	if (!multiplayer || authored.warp_type != WT_ALCUBIERRE) {
		return authored;
	}
	static const WarpParams conventional_arrival;
	static const WarpParams conventional_departure = [] {
		WarpParams params;
		params.direction = WarpDirection::WARP_OUT;
		return params;
	}();
	return authored.direction == WarpDirection::WARP_IN ? conventional_arrival : conventional_departure;
}

const WarpParams& shipfx_runtime_warp_params(int params_index)
{
	return shipfx_runtime_warp_params(Warp_params[params_index], (Game_mode & GM_MULTIPLAYER) != 0);
}

const WarpParams& shipfx_departure_warp_params(const ship& shipp)
{
	// Use the same conventional parameters that the engine uses for native warp in multiplayer.
	return shipfx_runtime_warp_params(Warp_params[shipp.warpout_params_index],
		shipp.cue_warpout_visual_only || (Game_mode & GM_MULTIPLAYER) != 0);
}

static std::unique_ptr<WarpEffect> shipfx_make_native_warpout(int objnum)
{
	return std::make_unique<WE_Alcubierre>(objnum, WarpDirection::WARP_OUT);
}

static int shipfx_warp_effect_type(int params_index)
{
	const int type = shipfx_runtime_warp_params(params_index).warp_type;
	if (type & WT_DEFAULT_WITH_FIREBALL) {
		return WT_DEFAULT;
	}
	return type;
}

void shipfx_prepare_warp_replacement(object* objp, int warpin_params_index, int warpout_params_index)
{
	auto& shipp = Ships[objp->instance];
	// Stock-to-stock swaps keep their historical behavior. For either direction of an
	// Alcubierre swap, don't leave flags that would drive an as-yet unstarted effect.
	if (shipp.warpin_effect && shipp.is_arriving(ship::warpstage::BOTH, true) &&
		(!shipp.flags[Ship::Ship_Flags::No_arrival_warp] || shipfx_alcubierre_owns_dock_member(objp)) &&
		(shipp.warpin_effect->isAlcubierre() || shipfx_warp_effect_type(warpin_params_index) == WT_ALCUBIERRE)) {
		shipp.warpin_effect->warpAbort();
		shipfx_actually_warpin(&shipp, objp);
		objp->phys_info.flags &= ~PF_SUPERCAP_WARP_IN;
	}
	if (shipp.warpout_effect && shipp.flags[Ship::Ship_Flags::Depart_warp] &&
		(!shipp.flags[Ship::Ship_Flags::No_departure_warp] || shipfx_alcubierre_warpout_active(objp)) &&
		(shipp.warpout_effect->isAlcubierre() || shipp.warpout_effect->isVisualAlcubierre() ||
			shipfx_warp_effect_type(warpout_params_index) == WT_ALCUBIERRE)) {
		shipp.warpout_effect->warpAbort();
		shipp.flags.remove(Ship::Ship_Flags::Depart_warp);
		objp->phys_info.flags &= ~(PF_WARP_OUT | PF_SUPERCAP_WARP_OUT);
		shipfx_recover_interrupted_alcubierre_departure(objp, AlcubierreInterruption::Failed);
	}
}

void ship_set_warp_effects(object *objp)
{
	int objnum = OBJ_INDEX(objp);
	ship *shipp = &Ships[objp->instance];
	shipfx_prepare_warp_replacement(objp, shipp->warpin_params_index, shipp->warpout_params_index);
	const int warpin_type = shipfx_warp_effect_type(shipp->warpin_params_index);
	const int warpout_type = shipfx_warp_effect_type(shipp->warpout_params_index);

	switch (warpin_type)
	{
		case WT_DEFAULT:
		case WT_KNOSSOS:
		case WT_DEFAULT_THEN_KNOSSOS:
			shipp->warpin_effect = std::make_unique<WE_Default>(objnum, WarpDirection::WARP_IN);
			break;
		case WT_ALCUBIERRE:
			shipp->warpin_effect = std::make_unique<WE_Alcubierre>(objnum, WarpDirection::WARP_IN);
			break;
		case WT_IN_PLACE_ANIM:
			shipp->warpin_effect = std::make_unique<WE_BSG>(objnum, WarpDirection::WARP_IN);
			break;
		case WT_SWEEPER:
			shipp->warpin_effect = std::make_unique<WE_Homeworld>(objnum, WarpDirection::WARP_IN);
			break;
		case WT_HYPERSPACE:
			shipp->warpin_effect = std::make_unique<WE_Hyperspace>(objnum, WarpDirection::WARP_IN);
			break;
		default:
			shipp->warpin_effect = std::make_unique<WarpEffect>();
	}

	switch (warpout_type)
	{
		case WT_DEFAULT:
		case WT_KNOSSOS:
		case WT_DEFAULT_THEN_KNOSSOS:
			shipp->warpout_effect = std::make_unique<WE_Default>(objnum, WarpDirection::WARP_OUT);
			break;
		case WT_ALCUBIERRE:
			shipp->warpout_effect = std::make_unique<WE_Alcubierre>(objnum, WarpDirection::WARP_OUT);
			break;
		case WT_IN_PLACE_ANIM:
			shipp->warpout_effect = std::make_unique<WE_BSG>(objnum, WarpDirection::WARP_OUT);
			break;
		case WT_SWEEPER:
			shipp->warpout_effect = std::make_unique<WE_Homeworld>(objnum, WarpDirection::WARP_OUT);
			break;
		case WT_HYPERSPACE:
			shipp->warpout_effect = std::make_unique<WE_Hyperspace>(objnum, WarpDirection::WARP_OUT);
			break;
		default:
			shipp->warpout_effect = std::make_unique<WarpEffect>();
	}

}

// returns true if a point is on the "wrong side" of a portal effect i.e. the unrendered side
bool point_is_clipped_by_warp(const vec3d* point, WarpEffect* warp_effect) {
	if (warp_effect == nullptr || !warp_effect->clipsAtPortal())
		return false;

	vec3d warp_pnt, relative_direction;
	matrix warp_orient;

	warp_effect->getWarpPosition(&warp_pnt);
	warp_effect->getWarpOrientation(&warp_orient);

	vm_vec_sub(&relative_direction, point, &warp_pnt);
	return vm_vec_dot(&relative_direction, &warp_orient.vec.fvec) < 0.0f;
}


//********************-----CLASS: WarpEffect-----********************//
WarpEffect::WarpEffect(int objnum, WarpDirection direction)
{
	m_objnum = objnum;
	m_direction = direction;

	if (m_objnum < 0)
		return;
	auto objp = &Objects[m_objnum];

	if (objp->type != OBJ_SHIP || objp->instance < 0)
		return;
	auto shipp = &Ships[objp->instance];

	if (shipp->ship_info_index >= 0)
	{
		//Setup courtesy variables
		m_shipnum = objp->instance;
		m_ship_info_index = shipp->ship_info_index;
		m_warp_params_index = (direction == WarpDirection::WARP_IN) ? shipp->warpin_params_index : shipp->warpout_params_index;
	}
}

bool WarpEffect::isValid() const
{
	if (m_objnum < 0 || m_shipnum < 0 || m_ship_info_index < 0)
		return false;

	return true;
}

void WarpEffect::pageIn()
{
}
void WarpEffect::pageOut()
{
}

int WarpEffect::warpStart()
{
	if(!this->isValid())
		return 0;

	return 1;
}

int WarpEffect::warpFrame(float  /*frametime*/)
{
	return 0;
}

int WarpEffect::warpShipClip(model_render_params * /*render_info*/)
{
	return 0;
}

int WarpEffect::warpShipRender()
{
	return 0;
}

int WarpEffect::warpEnd()
{
	if(!this->isValid())
		return 0;

	if (m_direction == WarpDirection::WARP_IN)
		shipfx_actually_warpin(&Ships[m_shipnum], &Objects[m_objnum]);
	else if (m_direction == WarpDirection::WARP_OUT)
		shipfx_actually_warpout(&Ships[m_shipnum], &Objects[m_objnum]);

	return 1;
}

int WarpEffect::getWarpPosition(vec3d *output) const
{
	if(!this->isValid())
		return 0;

	*output = Objects[m_objnum].pos;
	return 1;
}

int WarpEffect::getWarpOrientation(matrix* output) const
{
	if(!this->isValid())
		return 0;

	*output = Objects[m_objnum].orient;
	return 1;
}

//********************-----CLASS: WE_Default-----********************//
WE_Default::WE_Default(int objnum, WarpDirection direction, bool visual_alcubierre)
	: WarpEffect(objnum, direction), m_visual_alcubierre(visual_alcubierre)
{}

// ---------------------------------------------------------------------------------------------
// Alcubierre transits. The contract is tools/alcubierre/MODEL.md; alcubierre_metric.h holds the
// metric, trajectory and optics shared with the CPU reference solver.
// ---------------------------------------------------------------------------------------------

namespace alc = alcubierre;

// Sound/transition timing handed to the bubble fireball, and the margin added to the light tail (seconds).
static constexpr float ALCUBIERRE_TRANSITION_TIME = 1.4f;
static constexpr float ALCUBIERRE_TAIL_MARGIN = 0.25f;
static constexpr double ALCUBIERRE_ENGINE_RAMP = 1.4;
// Time constant of the nozzle afterglow once thrust has stopped (an assumption, MODEL.md section 12).
static constexpr double ALCUBIERRE_NOZZLE_COOLING = 2.0;
static constexpr double ALCUBIERRE_CULL_MARGIN = 100.0;
static constexpr int ALCUBIERRE_RESEED_PERIOD = 8;
static constexpr int ALCUBIERRE_SECOND_IMAGE_RESEED_PERIOD = 16;
// A single lattice point solve stops after this many integration steps (a ray trapped near the horizon).
static constexpr int ALCUBIERRE_LATTICE_MAX_STEPS = 20000;
// A lattice sample is carried forward along the rate of change between its last two solves, for at most this many
// field seconds since the later one, and only while that change is small against the image's distance.
static constexpr double ALCUBIERRE_MAX_EXTRAPOLATION = 0.5;
static constexpr double ALCUBIERRE_MAX_EXTRAPOLATION_JUMP = 0.2;
static constexpr bool ALCUBIERRE_TIMING_LOG = true;
static constexpr int ALCUBIERRE_TIMING_PERIOD = 120;
static constexpr int ALCUBIERRE_LIGHT_SOURCES_MAX = 4;
static constexpr int ALCUBIERRE_AMBIENT_DIRECTIONS = 64;
static constexpr int ALCUBIERRE_LIGHT_ITERATIONS = 10;
static constexpr int ALCUBIERRE_LIGHT_BACKTRACKS = 5;
static constexpr int ALCUBIERRE_LIGHT_MAX_STEPS = 300;
static constexpr int ALCUBIERRE_LIGHT_SEARCH_PERIOD = 4;
static constexpr int ALCUBIERRE_AMBIENT_PER_FRAME = 16;
static constexpr double ALCUBIERRE_LIGHT_TOLERANCE = 1.0e-4;
static constexpr double ALCUBIERRE_LIGHT_WALL_STEP = 0.1;
static constexpr double ALCUBIERRE_BRANCH_MERGE_ANGLE = 1.0e-4;
static constexpr double ALCUBIERRE_MAGNIFICATION_MAX = 64.0;
static constexpr double ALCUBIERRE_IMAGE_WALL_STEP = 0.1;
// Structural alloy assumption for the damage mapping (MODEL.md section 8).

static alc::Vec3 alcubierre_to_vec(const vec3d& v)
{
	return {v.xyz.x, v.xyz.y, v.xyz.z};
}

static vec3d alcubierre_to_vec3d(const alc::Vec3& v)
{
	vec3d out;
	out.xyz.x = static_cast<float>(v.x);
	out.xyz.y = static_cast<float>(v.y);
	out.xyz.z = static_cast<float>(v.z);
	return out;
}

static alc::Frame alcubierre_to_frame(const matrix& m)
{
	return {alcubierre_to_vec(m.vec.rvec), alcubierre_to_vec(m.vec.uvec), alcubierre_to_vec(m.vec.fvec)};
}

// Render-only copy of one ship of a departed transit assembly.
// Diagnostics for the transit code go to the file named by the environment variable ALCUBIERRE_TRACE_FILE.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
static void alcubierre_trace(const char* format, ...)
{
	static FILE* file = nullptr;
	static bool opened = false;
	if (!opened) {
		opened = true;
		if (const char* path = std::getenv("ALCUBIERRE_TRACE_FILE")) {
			file = fopen(path, "a");
		}
	}
	if (!file) {
		return;
	}
	fprintf(file, "[%.3f] ", f2fl(Missiontime));
	va_list args;
	va_start(args, format);
	vfprintf(file, format, args);
	va_end(args);
	fflush(file);
}

struct AlcubierreProxyPart {
	int model_num = -1;
	int model_instance_num = -1;
	matrix orient = vmd_identity_matrix;
	vec3d offset = vmd_zero_vector; // from the bubble centre, world axes
	int insignia_bitmap = -1;
	bool no_lighting = false;
	bool uses_team_colors = false;
	SCP_string team_name;
	SCP_string secondary_team_name;
	fix team_change_timestamp = 0;
	int team_change_time = 0;
};

// One cell of the hull for the tide (MODEL.md section 8): a box of the hull with a free-fall cloud of its own, integrated
// only while a wall reaches the box. The cloud sits at the point of the box nearest the wall path of the crossing.
struct AlcubierreTideCell {
	alc::Vec3 offset;        // centre of the cell's box from the object's position, in the object's axes
	alc::Vec3 half;          // half-extents of the box; for a ball (an object without a model) the radius in every component
	bool ball = false;       // the cell is a ball of radius half.x about offset and not a box
	double weight = 0.0;     // volume fraction of the hull; the weights of a crossing add to 1
	double extent = 0.0;     // cloud extent e = min(0.5 * object radius / n, 0.12 R_wall), n the largest cell count along an axis
	bool anchored = false;   // anchor is set (the wall has reached the cell at least once in this crossing)
	alc::Vec3 anchor;        // the cloud's centre from the object's position, in the object's axes: kept for the crossing
	bool active = false;     // the cloud exists (the cell was integrated in an earlier frame of the crossing)
	alc::CrossingCloud cloud;
	// Time the wall reached the cell that the cloud has not been integrated over yet (the frame budget skipped it): the cloud is
	// integrated over [pending_from, pending_to] when the budget allows, at most ALCUBIERRE_TIDE_CATCHUP_MAX seconds back from
	// pending_to. pending_time is the sum of the frames' lengths in that span, which is longer by the gaps between them.
	double pending_from = 0.0;
	double pending_to = 0.0;
	double pending_time = 0.0;
	double reach_time = 0.0;       // seconds the wall reached the cell in this crossing (frame by frame)
	double gap_time = 0.0;         // seconds inside a pending span in which it did not
	double integrated_time = 0.0;  // seconds the cloud has been integrated over
	double dropped_time = 0.0;     // reach time beyond the catch-up cap, which is not integrated
};

struct AlcubierreCrossing {
	int signature = -1;
	std::uint64_t subsystem_generation = 0;
	char name[NAME_LENGTH] = "";
	bool seen = false;
	bool is_ship = false;
	int transit_id = 0;
	SCP_vector<AlcubierreTideCell> cells;
	bool begun = false;
	double peak_strain = 0.0;   // largest cloud strain of any cell
	double damage_paid = 0.0;   // hull fraction charged so far: the sum over the cells of weight * Phi(peak strain of the cell)
	double hull_reference = 1.0; // hull points that damage_paid = 1 stands for: the hull maximum when the crossing began
	double hull_charged = 0.0;  // hull points charged so far; the next hit is hull_reference * damage_paid minus this
	bool lethal_sent = false;   // the hit that kills the target (damage_paid reached 1) has been sent
	int deferred_cells = 0;     // cell-frames whose integration the frame budget skipped
	// Static metric buffer record of this crossing (MODEL.md section 13), logged when the crossing ends.
	bool braced = false;
	double s_min = 1.0;
	double demand_peak = 0.0;
	double capacity = 0.0;
	double hull_damage = 0.0;
	alc::Vec3 shove;                  // displacement against the Newtonian step, summed over the crossing
	double orbital_applied_peak = 0.0;   // largest |orbital impulse| given to the hull in a frame while braced (hull radii x speed)
	double orbital_anchor_peak = 0.0;    // the same sum with every cell taking the hull's change at its anchor, for comparison
};

// The interior directions that carried a light to the hull on the previous frame (warm start of the next solve).
struct AlcubierreLightTrack {
	alc::Vec3 root[2];
	bool have[2] = {false, false};
	bool searched = false;
	int next_seed = 0;
};

// ---- Worker jobs ---------------------------------------------------------------------------------
// The lattice and the interior lighting are solved on worker threads from a snapshot of plain data. A job owns its
// input, its warm-start state and its output. The main thread touches a job only while its batch is not in flight
// (it fills the input and submits), or after the batch is done (it reads the output). The workers use only
// alcubierre:: math and the job's own members.

namespace aw = alcubierre_workers;

// Result age bound: the displayed result is never older than this many frames.
static constexpr int ALCUBIERRE_MAX_RESULT_AGE = 2;
// A job that has run this long without finishing is waited for: the shown results would otherwise keep ageing.
static constexpr std::uint64_t ALCUBIERRE_JOB_STALL_US = 250000;
static constexpr int ALCUBIERRE_FIRST_SOLVE_PASSES = 8;

struct AlcubierreImageState {
	bool have = false;
	alc::Vec3 dir;
	alc::Vec3 displacement;  // apparent position minus true position at the solve
	alc::Vec3 rate;          // displacement change per field second between the last two solves
	double clock = 0.0;      // field clock of the solve
	double g = 1.0;
	double apparent_distance = 0.0;
};

struct AlcubierreLatticeJob {
	// Input.
	alc::Field field;
	alc::Frame body;
	double clock = 0.0;
	alc::Vec3 observer;
	alc::Vec3 drift_shift;
	alc::Vec3 box_min;
	alc::Vec3 box_max;
	alc::Vec3 right;
	alc::Vec3 up;
	alc::Vec3 forward;
	alc::Vec3 center_lab;
	double hull_exist_min = -1.0e9;
	int frame = 0;
	bool cold = false;   // no earlier solve to warm-start from: every point searches for its images now
	alc::TraceOptions options;
	// Results of the last harvested job (read by the workers as warm starts) and of the running one.
	std::array<AlcubierreImageState, ALCUBIERRE_LATTICE_MAX> previous[ALCUBIERRE_IMAGE_SETS];
	std::array<AlcubierreImageState, ALCUBIERRE_LATTICE_MAX> next[ALCUBIERRE_IMAGE_SETS];
	std::atomic<std::uint64_t> work_us{0};
	aw::Batch batch;
	bool in_flight = false;
	bool have_results = false;   // previous holds a solve that may be shown
	bool ever_solved = false;
	int submitted_frame = 0;
	std::uint64_t submitted_us = 0;
};

struct AlcubierreLightSource {
	alc::Vec3 direction;   // from the bubble centre toward the light, world axes
	alc::Vec3 color;       // colour times intensity, as the engine hands it to a shader
};

struct AlcubierreLightRoot {
	alc::Vec3 direction;   // interior direction the light reaches the hull from
	double g = 1.0;        // frequency ratio of that light at the hull
	double magnification = 1.0;
	bool found = false;
};

struct AlcubierreLightJob {
	// Input.
	alc::Field field;
	double clock = 0.0;
	alc::Vec3 centre;
	alc::TraceOptions options;
	int source_count = 0;
	AlcubierreLightSource sources[ALCUBIERRE_LIGHT_SOURCES_MAX];
	int held_source_count = 0;
	AlcubierreLightSource held_sources[ALCUBIERRE_LIGHT_SOURCES_MAX];
	bool search[ALCUBIERRE_LIGHT_SOURCES_MAX] = {};
	int ambient_first = 0;
	int ambient_count = 0;
	// Warm-start state, worker-owned while the job is in flight.
	AlcubierreLightTrack tracks[ALCUBIERRE_LIGHT_SOURCES_MAX];
	// Output.
	AlcubierreLightRoot roots[ALCUBIERRE_LIGHT_SOURCES_MAX][2];
	int root_count[ALCUBIERRE_LIGHT_SOURCES_MAX] = {};
	std::array<float, ALCUBIERRE_AMBIENT_DIRECTIONS> ambient_luminance{};
	std::atomic<int> traces{0};
	aw::Batch batch;
	bool in_flight = false;
	bool have_results = false;
	int submitted_frame = 0;
	std::uint64_t submitted_us = 0;
	// Harvested copy used to compose the hull lights.
	AlcubierreLightRoot held_roots[ALCUBIERRE_LIGHT_SOURCES_MAX][2];
	int held_count[ALCUBIERRE_LIGHT_SOURCES_MAX] = {};
	int ambient_cursor = 0;
	bool ambient_seeded = false;
};

struct AlcubierreTransit {
	int id = 0;
	alc::Field field;                 // field frame: the frame moving with the pre-transit drift
	alc::Frame body;
	matrix heading = vmd_identity_matrix;
	vec3d drift = vmd_zero_vector;
	bool finish_after_mechanics = false; // the endpoint has been reached; interception and tide still have priority
	double ref_time = 0;              // lab position = field position + drift * (clock - ref_time)
	double clock = 0;
	double previous_clock = 0;        // field clock of the previous frame, the start of the current interval
	double leg_end = 0;               // clock at which the gameplay leg completes
	double despawn_clock = 0;
	double tail_cap = 0;              // departure: render cap after despawn
	bool arriving = false;
	object_h solid_contact; // assigned by ordinary collision processing, consumed after it
	bool ship_active = true;
	bool noninteractive = false; // native optics and movement, excluded from world interactions
	bool interacts() const { return ship_active && !noninteractive; }
	bool visual_only = false;  // no members, swept tests, gameplay fields, or hull optics
	object_h visual_departing_ship; // position reference only; never owns the ship
	float hull_radius = 0.0f;
	double hull_exist_min = -1.0e9;   // arrivals: the hull does not exist before the transit starts
	SCP_vector<object_h> members;
	object_h bubble;
	SCP_vector<AlcubierreProxyPart> proxies;
	SCP_vector<AlcubierreCrossing> crossings;
	AlcubierreHullOptics optics[ALCUBIERRE_IMAGE_SETS];     // one lattice per image branch
	std::unique_ptr<AlcubierreLatticeJob> lattice_job;
	std::unique_ptr<AlcubierreLightJob> light_job;
	float ambient_scale = 1.0f;       // mean luminance of M(g) over the interior directions
	double apparent_distance = 1.0e30;
	int dark_frames = 0;
	bool optics_solved = false;
	bool culled = false;
	double plume_heat = -1.0;         // remaining nozzle heat, 0 to 1; negative until first read
	double plume_clock = 0;
	bool buffer_contact_pending = false; // clip the sweep before collisions; settle the outcome afterward
};

static SCP_vector<std::unique_ptr<AlcubierreTransit>> Alcubierre_transits;
// An early dropout still has a real swept prefix for this collision pass.
struct AlcubierreReleasedMember {
	object_h handle;
	int transit_id;
	vec3d planned_pos;
	bool impacted = false;
};
static SCP_vector<AlcubierreReleasedMember> Alcubierre_released_this_frame;
static int Alcubierre_next_id = 1;
// Duration represented by a full ordinary-object sweep this frame, in field-clock units.
static float Alcubierre_collision_frame_step = 0.0f;

// Static metric buffer state (MODEL.md section 13).
constexpr double ALCUBIERRE_BUFFER_NEVER = 1.0e9;

struct AlcubierreBufferSample {
	double time = 0.0;
	vec3d position = vmd_zero_vector;
};

struct AlcubierreBufferState {
	object_h object;
	std::uint64_t subsystem_generation = 0;
	bool braced = false;
	bool auto_brace = true;
	bool auto_explicit = false;                // set through the sexp: the ship's own choice overrides the player option
	double t_on = ALCUBIERRE_BUFFER_NEVER;     // mission seconds of the brace (never: not braced yet)
	double t_off = ALCUBIERRE_BUFFER_NEVER;    // mission seconds of the release
	double lockout_until = -ALCUBIERRE_BUFFER_NEVER;
	double cooldown_until = -ALCUBIERRE_BUFFER_NEVER;   // no new brace before this (+Cooldown after every end)
	SCP_vector<int> blocked_transits;          // transits whose wall was on the hull when the last brace ended
	bool nonfinite_logged = false;
	SCP_vector<int> refusals_logged;           // 4 * transit id + reason of the predicted walls whose refused brace was logged
	double strength = 1.0;                     // s of the last frame, before the ramp
	double demand = 0.0;                       // total demand of the last frame at strength 1
	double demand_peak = 0.0;
	double flow_peak = 0.0;                    // largest matched flow |u| / c over the brace
	bool overloaded = false;
	SCP_vector<AlcubierreBufferSample> history;
};

static SCP_vector<AlcubierreBufferState> Alcubierre_buffers;
static SCP_vector<int> Alcubierre_engineless_logged;   // signatures of the ships whose refused brace was logged
static double Alcubierre_next_prediction = 0.0;
static int Alcubierre_tide_cells_used = 0;             // cells integrated in this frame
static int Alcubierre_tide_deferred = 0;               // cells the budget skipped in this frame
static int Alcubierre_tide_first_deferred = -1;        // signature of the first object with a skipped cell in this frame
static int Alcubierre_tide_resume = -1;                // the object that starts the budget in this frame (the one skipped first before)
static int Alcubierre_tide_transit_used = 0;           // cells integrated for the transit being processed
static int Alcubierre_tide_transit_limit = 0;          // most cells that transit may integrate in this frame
static int Alcubierre_tide_transit_deferred = 0;       // cells of that transit the budget skipped
static unsigned Alcubierre_tide_rotation = 0;          // frames of a short budget so far: the order of the transits is turned by it
static bool Alcubierre_tide_pressure = false;          // the budget skipped cells in the last frame
static double Alcubierre_catchup_dropped = 0.0;        // seconds of reach beyond the catch-up cap in this frame
static double Alcubierre_fixed_clock = 0.0;            // ALCUBIERRE_FIXED_DT: the clock of the buffer, one step per frame

// ALCUBIERRE_FIXED_DT (alcubierre_render.h): the step of the transit clocks, the mechanics and the buffer clock in a frame,
// instead of the frame time. Single player only.
static double alcubierre_active_fixed_step()
{
	return (Game_mode & GM_MULTIPLAYER) ? 0.0 : alcubierre_fixed_step();
}

static float alcubierre_step_for(float frametime)
{
	const double fixed = alcubierre_active_fixed_step();
	return (fixed > 0.0 && frametime > 0.0f) ? static_cast<float>(fixed) : frametime;
}

std::uint64_t alcubierre_thread_cycles()
{
#ifdef _WIN32
	ULONG64 cycles = 0;
	return QueryThreadCycleTime(GetCurrentThread(), &cycles) ? static_cast<std::uint64_t>(cycles) : 0;
#else
	return 0;
#endif
}

static AlcubierreTransit* alcubierre_find(int id)
{
	for (auto& transit : Alcubierre_transits) {
		if (transit->id == id) {
			return transit.get();
		}
	}
	return nullptr;
}

static alc::Vec3 alcubierre_drift_shift(const AlcubierreTransit& transit)
{
	return alcubierre_to_vec(transit.drift) * (transit.clock - transit.ref_time);
}

static vec3d alcubierre_lab_center(const AlcubierreTransit& transit)
{
	return alcubierre_to_vec3d(alc::center(transit.field.trajectory, transit.clock) + alcubierre_drift_shift(transit));
}

static void alcubierre_anchor_departure_visual(AlcubierreTransit& transit, const object& ship)
{
	// The metric profile controls distortion; stock movement controls the visible center.
	auto& trajectory = transit.field.trajectory;
	trajectory.anchor = alcubierre_to_vec(ship.pos) - trajectory.heading * alc::center_offset(trajectory, transit.clock);
}

static void alcubierre_notify_transition(object* source, bool arriving, bool forming)
{
	if (OnAlcubierreWarpPulse->isActive()) {
		OnAlcubierreWarpPulse->run(scripting::hooks::ShipSourceConditions{&Ships[source->instance]},
			scripting::hook_param_list(scripting::hook_param("Self", 'o', source),
				scripting::hook_param("Arriving", 'b', arriving), scripting::hook_param("Forming", 'b', forming)));
	}
}

static void alcubierre_clear_proxies(AlcubierreTransit& transit)
{
	for (auto& part : transit.proxies) {
		if (part.model_instance_num >= 0) {
			model_delete_instance(part.model_instance_num);
		}
	}
	transit.proxies.clear();
}

static std::unique_ptr<aw::Pool> Alcubierre_pool;

// Workers run below normal priority so a solve never takes a core from the render thread; ALCUBIERRE_WORKER_PRIORITY=0
// keeps normal priority.
static void alcubierre_worker_init()
{
#ifdef _WIN32
	const char* text = std::getenv("ALCUBIERRE_WORKER_PRIORITY");
	if (text == nullptr || std::atoi(text) != 0) {
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
	}
#endif
}

// Half of hardware_concurrency() workers, at least one; ALCUBIERRE_WORKERS overrides it (0 solves on the calling thread).
static aw::Pool& alcubierre_pool()
{
	if (!Alcubierre_pool) {
		constexpr long max_workers = 64;
		int workers = static_cast<int>(std::clamp(std::thread::hardware_concurrency() / 2, 1u,
			static_cast<unsigned>(max_workers)));
		if (const char* text = std::getenv("ALCUBIERRE_WORKERS")) {
			char* end = nullptr;
			const long requested = std::strtol(text, &end, 10);
			if (end != text && *end == '\0') {
				workers = static_cast<int>(std::clamp(requested, 0L, max_workers));
			}
		}
		Alcubierre_pool = std::make_unique<aw::Pool>(workers, alcubierre_worker_init);
	}
	return *Alcubierre_pool;
}

// Waits until no batch of this transit is running.
static void alcubierre_finish_jobs(AlcubierreTransit& transit)
{
	if (transit.lattice_job && transit.lattice_job->in_flight) {
		alcubierre_pool().wait(transit.lattice_job->batch);
		transit.lattice_job->in_flight = false;
	}
	if (transit.light_job && transit.light_job->in_flight) {
		alcubierre_pool().wait(transit.light_job->batch);
		transit.light_job->in_flight = false;
	}
}

static void alcubierre_log_crossing(const AlcubierreCrossing& crossing);

static void alcubierre_remove_transit(int id)
{
	for (auto it = Alcubierre_transits.begin(); it != Alcubierre_transits.end(); ++it) {
		if ((*it)->id != id) {
			continue;
		}
		for (const auto& crossing : (*it)->crossings) {
			alcubierre_log_crossing(crossing);
		}
		alcubierre_finish_jobs(**it);
		alcubierre_clear_proxies(**it);
		if (auto* bubble = (*it)->bubble.objp_or_null()) {
			fireball_alcubierre_release(bubble);
		}
		Alcubierre_transits.erase(it);
		return;
	}
}

void shipfx_alcubierre_reset()
{
	for (auto& transit : Alcubierre_transits) {
		alcubierre_finish_jobs(*transit);
		alcubierre_clear_proxies(*transit);
	}
	Alcubierre_transits.clear();
	Alcubierre_released_this_frame.clear();
	Alcubierre_pool.reset();
	Alcubierre_buffers.clear();
	Alcubierre_engineless_logged.clear();
	Alcubierre_next_prediction = 0.0;
	Alcubierre_fixed_clock = 0.0;
	Alcubierre_collision_frame_step = 0.0f;
	Alcubierre_tide_resume = -1;
	Alcubierre_tide_rotation = 0;
	Alcubierre_tide_pressure = false;
}

// ---- Hull image (MODEL.md section 6) ---------------------------------------------------------

// Half-extents of the view frustum at unit depth, read from the projection matrix the scene is drawn with (the
// projection takes the field of view as the vertical one and widens it by the aspect ratio).
static void alcubierre_view_tangents(double& tan_x, double& tan_y)
{
	const float* projection = gr_projection_matrix.a1d;
	tan_x = (1.0 + std::fabs(projection[8])) / std::max(1.0e-6, static_cast<double>(std::fabs(projection[0])));
	tan_y = (1.0 + std::fabs(projection[9])) / std::max(1.0e-6, static_cast<double>(std::fabs(projection[5])));
}

struct AlcubierreFrustum {
	vec3d eye;
	matrix orient;
	double tan_x;
	double tan_y;
};

static AlcubierreFrustum alcubierre_camera_frustum()
{
	AlcubierreFrustum frustum;
	frustum.eye = Eye_position;
	frustum.orient = Eye_matrix;
	alcubierre_view_tangents(frustum.tan_x, frustum.tan_y);
	return frustum;
}

// True when a sphere around the point is beyond one of the frustum planes.
static bool alcubierre_sphere_outside(const AlcubierreFrustum& frustum, const vec3d& point, double radius)
{
	vec3d rel;
	vm_vec_sub(&rel, &point, &frustum.eye);
	const double x = vm_vec_dot(&rel, &frustum.orient.vec.rvec);
	const double y = vm_vec_dot(&rel, &frustum.orient.vec.uvec);
	const double z = vm_vec_dot(&rel, &frustum.orient.vec.fvec);
	const double slack_x = radius * std::sqrt(1.0 + frustum.tan_x * frustum.tan_x);
	const double slack_y = radius * std::sqrt(1.0 + frustum.tan_y * frustum.tan_y);
	return z < -radius || x - frustum.tan_x * z > slack_x || -x - frustum.tan_x * z > slack_x ||
		y - frustum.tan_y * z > slack_y || -y - frustum.tan_y * z > slack_y;
}

// Conservative: true only when the swept bubble (now and over the history window) is outside the view. The
// margin covers the hull image being displaced from the true position by retardation.
static bool alcubierre_swept_bubble_outside(const AlcubierreTransit& transit, const AlcubierreFrustum& frustum)
{
	const double r_out = transit.field.shape.outer();
	const vec3d now = alcubierre_to_vec3d(alc::center(transit.field.trajectory, transit.clock) + alcubierre_drift_shift(transit));
	const double t_old = transit.clock - alc::kHistoryWindow;
	const vec3d old = alcubierre_to_vec3d(alc::center(transit.field.trajectory, t_old) +
		alcubierre_to_vec(transit.drift) * (t_old - transit.ref_time));
	vec3d mid;
	vm_vec_avg(&mid, &now, &old);
	const double reach = std::max(vm_vec_dist(&frustum.eye, &now), vm_vec_dist(&frustum.eye, &old));
	const double margin = r_out + ALCUBIERRE_CULL_MARGIN + 0.1 * reach + 0.5 * vm_vec_dist(&now, &old);
	// The segment is outside when its midpoint is beyond a plane by more than half its length; all three
	// spheres are then beyond that plane and so is every point between them.
	return alcubierre_sphere_outside(frustum, now, margin) && alcubierre_sphere_outside(frustum, old, margin) &&
		alcubierre_sphere_outside(frustum, mid, margin);
}

// A rootless lattice point retries the full seed search only on a stagger.
static bool alcubierre_reseed_due(int index, int frame)
{
	return (frame + index) % ALCUBIERRE_RESEED_PERIOD == 0;
}

// The lattice samples are displacements from the true body points, so a stale lattice still follows the hull.
static void alcubierre_update_optics_pose(AlcubierreTransit& transit)
{
	for (auto& optics : transit.optics) {
		optics.transit_id = transit.id;
		optics.center = alcubierre_lab_center(transit);
		optics.right = transit.heading.vec.rvec;
		optics.up = transit.heading.vec.uvec;
		optics.forward = transit.heading.vec.fvec;
	}
}

// Body-frame position of lattice point `index`.
static alc::Vec3 alcubierre_lattice_body_point(const AlcubierreLatticeJob& job, int index)
{
	const int iz = index % ALCUBIERRE_LATTICE_Z;
	const int iy = (index / ALCUBIERRE_LATTICE_Z) % ALCUBIERRE_LATTICE_Y;
	const int ix = index / (ALCUBIERRE_LATTICE_Z * ALCUBIERRE_LATTICE_Y);
	const double fx = static_cast<double>(ix) / (ALCUBIERRE_LATTICE_X - 1);
	const double fy = static_cast<double>(iy) / (ALCUBIERRE_LATTICE_Y - 1);
	const double fz = static_cast<double>(iz) / (ALCUBIERRE_LATTICE_Z - 1);
	return {job.box_min.x + (job.box_max.x - job.box_min.x) * fx,
		job.box_min.y + (job.box_max.y - job.box_min.y) * fy,
		job.box_min.z + (job.box_max.z - job.box_min.z) * fz};
}

static int Alcubierre_two_image_points = 0;            // lattice points that had both images, since the last log
static int Alcubierre_solved_points = 0;               // lattice points solved, since the last log

// True when two solutions are the same image of the point.
static bool alcubierre_same_image(const alc::ImageSolution& a, const alc::ImageSolution& b)
{
	return a.found && b.found &&
		std::acos(std::clamp(alc::dot(a.view_dir, b.view_dir), -1.0, 1.0)) < ALCUBIERRE_BRANCH_MERGE_ANGLE;
}

// Direction of an adjacent lattice point's image on this branch from the previous solve, or false when none of the
// adjacent points had one.
static bool alcubierre_neighbour_direction(const AlcubierreLatticeJob& job, int set, int index, alc::Vec3& direction)
{
	const int iz = index % ALCUBIERRE_LATTICE_Z;
	const int iy = (index / ALCUBIERRE_LATTICE_Z) % ALCUBIERRE_LATTICE_Y;
	const int ix = index / (ALCUBIERRE_LATTICE_Z * ALCUBIERRE_LATTICE_Y);
	const int stride[3] = {ALCUBIERRE_LATTICE_Z * ALCUBIERRE_LATTICE_Y, ALCUBIERRE_LATTICE_Z, 1};
	const int at[3] = {ix, iy, iz};
	const int size[3] = {ALCUBIERRE_LATTICE_X, ALCUBIERRE_LATTICE_Y, ALCUBIERRE_LATTICE_Z};
	for (int axis = 2; axis >= 0; --axis) {
		for (int side = -1; side <= 1; side += 2) {
			const int moved = at[axis] + side;
			if (moved < 0 || moved >= size[axis]) {
				continue;
			}
			const AlcubierreImageState& state = job.previous[set][index + side * stride[axis]];
			if (state.have) {
				direction = state.dir;
				return true;
			}
		}
	}
	return false;
}

// Each lattice point follows up to two image branches. A branch continues from its last direction; a branch
// that stops converging is gone (a pair meeting at a fold), and a root that appears is picked up by the
// neighbour direction or the periodic seed search (a pair born at a fold). Nothing fades.
static void alcubierre_find_point_images(const AlcubierreLatticeJob& job, int index, const alc::Vec3& y,
	alc::ImageSolution (&image)[ALCUBIERRE_IMAGE_SETS])
{
	const double t = job.clock;
	for (int set = 0; set < ALCUBIERRE_IMAGE_SETS; ++set) {
		if (!job.previous[set][index].have) {
			continue;
		}
		image[set] = alc::solve_image(job.field, job.body, t, job.observer, y, job.previous[set][index].dir, job.options);
	}
	if (alcubierre_same_image(image[0], image[1])) {
		image[1] = alc::ImageSolution();
	}
	for (int set = 0; set < ALCUBIERRE_IMAGE_SETS; ++set) {
		alc::Vec3 neighbour;
		if (image[set].found || !alcubierre_neighbour_direction(job, set, index, neighbour)) {
			continue;
		}
		const alc::ImageSolution trial = alc::solve_image(job.field, job.body, t, job.observer, y, neighbour, job.options);
		if (trial.found && !alcubierre_same_image(trial, image[1 - set])) {
			image[set] = trial;
		}
	}
	const bool has_image = image[0].found || image[1].found;
	const bool search_due = job.cold || (has_image ? (job.frame + index) % ALCUBIERRE_SECOND_IMAGE_RESEED_PERIOD == 0 :
		alcubierre_reseed_due(index, job.frame));
	if ((!image[0].found || !image[1].found) && search_due) {
		const alc::Vec3* hint = job.previous[0][index].have ? &job.previous[0][index].dir :
			(job.previous[1][index].have ? &job.previous[1][index].dir : nullptr);
		const std::vector<alc::ImageSolution> all = alc::solve_images(job.field, job.body, t, job.observer, y, hint,
			ALCUBIERRE_IMAGE_SETS, job.options);
		for (const auto& root : all) {
			if (alcubierre_same_image(root, image[0]) || alcubierre_same_image(root, image[1])) {
				continue;
			}
			const int set = image[0].found ? 1 : 0;
			if (!image[set].found) {
				image[set] = root;
			}
		}
	}
}

static void alcubierre_store_point_image(AlcubierreLatticeJob& job, int set, int index, const alc::Vec3& y,
	const alc::ImageSolution& image)
{
	AlcubierreImageState& out = job.next[set][index];
	const AlcubierreImageState& before = job.previous[set][index];
	out = AlcubierreImageState();
	if (!(image.found && image.t_emit >= job.hull_exist_min && std::isfinite(image.apparent_distance))) {
		return;
	}
	const alc::Vec3 apparent = job.observer + image.view_dir * image.apparent_distance + job.drift_shift;
	const alc::Vec3 truth = job.center_lab + job.right * y.x + job.up * y.y + job.forward * y.z;
	const alc::Vec3 displacement = apparent - truth;
	const double interval = job.clock - before.clock;
	const alc::Vec3 change = displacement - before.displacement;
	const bool smooth = before.have && interval > 1.0e-4 && interval < ALCUBIERRE_MAX_EXTRAPOLATION &&
		alc::length(change) < ALCUBIERRE_MAX_EXTRAPOLATION_JUMP * image.apparent_distance;
	out.have = true;
	out.dir = image.view_dir;
	out.displacement = displacement;
	out.rate = smooth ? change * (1.0 / interval) : alc::Vec3{0.0, 0.0, 0.0};
	out.clock = job.clock;
	out.g = std::clamp(image.g, 1.0 / 64.0, 64.0);
	out.apparent_distance = image.apparent_distance;
}

// Worker item: both image branches of one lattice point.
static void alcubierre_lattice_item(void* context, int index)
{
	auto& job = *static_cast<AlcubierreLatticeJob*>(context);
	const auto start = std::chrono::steady_clock::now();
	const alc::Vec3 y = alcubierre_lattice_body_point(job, index);
	alc::ImageSolution image[ALCUBIERRE_IMAGE_SETS];
	alcubierre_find_point_images(job, index, y, image);
	for (int set = 0; set < ALCUBIERRE_IMAGE_SETS; ++set) {
		alcubierre_store_point_image(job, set, index, y, image[set]);
	}
	const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
	job.work_us.fetch_add(static_cast<std::uint64_t>(elapsed.count()), std::memory_order_relaxed);
}

static AlcubierreLatticeJob& alcubierre_lattice_job(AlcubierreTransit& transit)
{
	if (!transit.lattice_job) {
		transit.lattice_job = std::make_unique<AlcubierreLatticeJob>();
	}
	return *transit.lattice_job;
}

static bool alcubierre_prev_have(const AlcubierreTransit& transit, int set, int index)
{
	return transit.lattice_job && transit.lattice_job->previous[set][index].have;
}

static alc::Vec3 alcubierre_prev_dir(const AlcubierreTransit& transit, int set, int index)
{
	return transit.lattice_job->previous[set][index].dir;
}

// A point that was not re-solved this frame is shown at its last solved displacement carried forward along the rate
// at which that displacement was changing, so that a result that is a frame or two old does not lag the hull.
static void alcubierre_extrapolate_samples(AlcubierreTransit& transit)
{
	if (!transit.lattice_job) {
		return;
	}
	const AlcubierreLatticeJob& job = *transit.lattice_job;
	if (job.in_flight && !job.have_results) {
		// The first solve is still writing the directions on a worker.
		for (auto& set : transit.optics) {
			for (vec4& sample : set.samples) {
				sample.xyzw.x = sample.xyzw.y = sample.xyzw.z = sample.xyzw.w = 0.0f;
			}
		}
		return;
	}
	for (int set = 0; set < ALCUBIERRE_IMAGE_SETS; ++set) {
		for (int index = 0; index < ALCUBIERRE_LATTICE_MAX; ++index) {
			vec4& sample = transit.optics[set].samples[index];
			const AlcubierreImageState& state = job.previous[set][index];
			if (!state.have) {
				sample.xyzw.x = sample.xyzw.y = sample.xyzw.z = sample.xyzw.w = 0.0f;
				continue;
			}
			const double age = std::clamp(transit.clock - state.clock, 0.0, ALCUBIERRE_MAX_EXTRAPOLATION);
			const alc::Vec3 shown = state.displacement + state.rate * age;
			sample.xyzw.x = static_cast<float>(shown.x);
			sample.xyzw.y = static_cast<float>(shown.y);
			sample.xyzw.z = static_cast<float>(shown.z);
			sample.xyzw.w = static_cast<float>(state.g);
		}
	}
}

static std::uint64_t Alcubierre_job_latency_us = 0;   // submit to harvest, summed since the last log
static std::uint64_t Alcubierre_job_work_us = 0;      // worker CPU time, summed since the last log
static int Alcubierre_job_count = 0;

// The results of a finished lattice job become the shown lattice.
static void alcubierre_harvest_lattice(AlcubierreTransit& transit)
{
	AlcubierreLatticeJob& job = *transit.lattice_job;
	job.in_flight = false;
	job.previous[0] = job.next[0];
	job.previous[1] = job.next[1];
	job.have_results = true;
	job.ever_solved = true;
	Alcubierre_job_latency_us += timer_get_microseconds() - job.submitted_us;
	Alcubierre_job_work_us += job.work_us.exchange(0, std::memory_order_relaxed);
	++Alcubierre_job_count;

	for (int index = 0; index < ALCUBIERRE_LATTICE_MAX; ++index) {
		++Alcubierre_solved_points;
		Alcubierre_two_image_points += (job.previous[0][index].have && job.previous[1][index].have) ? 1 : 0;
	}
	const int centre = ALCUBIERRE_LATTICE_MAX / 2;
	const int set = job.previous[0][centre].have ? 0 : 1;
	transit.apparent_distance = job.previous[set][centre].have ? job.previous[set][centre].apparent_distance : 1.0e30;
}

static void alcubierre_fill_lattice_job(AlcubierreTransit& transit, AlcubierreLatticeJob& job, const vec3d& eye, int frame)
{
	job.drift_shift = alcubierre_drift_shift(transit);
	job.observer = alcubierre_to_vec(eye) - job.drift_shift;
	job.options.wall_step = ALCUBIERRE_IMAGE_WALL_STEP;
	job.options.max_steps = ALCUBIERRE_LATTICE_MAX_STEPS;
	job.frame = frame;
	job.cold = !job.have_results;
	job.field = transit.field;
	job.body = transit.body;
	job.clock = transit.clock;
	job.hull_exist_min = transit.hull_exist_min;
	const auto& optics = transit.optics[0];
	job.box_min = alcubierre_to_vec(optics.box_min);
	job.box_max = alcubierre_to_vec(optics.box_max);
	job.right = alcubierre_to_vec(transit.heading.vec.rvec);
	job.up = alcubierre_to_vec(transit.heading.vec.uvec);
	job.forward = alcubierre_to_vec(transit.heading.vec.fvec);
	job.center_lab = alcubierre_to_vec(optics.center);
}

// Lattice points that have an image on either branch.
static int alcubierre_covered_points(const AlcubierreLatticeJob& job)
{
	int covered = 0;
	for (int index = 0; index < ALCUBIERRE_LATTICE_MAX; ++index) {
		covered += (job.previous[0][index].have || job.previous[1][index].have) ? 1 : 0;
	}
	return covered;
}

// One pass over the whole lattice on the calling thread: each point searches from what the last pass found for it
// and its neighbours, and the pass becomes the directions the next one starts from.
static void alcubierre_lattice_pass(AlcubierreLatticeJob& job)
{
	for (int index = 0; index < ALCUBIERRE_LATTICE_MAX; ++index) {
		alcubierre_lattice_item(&job, index);
	}
	job.previous[0] = job.next[0];
	job.previous[1] = job.next[1];
}

// The first solve of a transit has no earlier directions to start from. It runs on one worker as a single item: a
// cold pass, then further passes over the whole lattice, each starting from the directions the last one found for
// the point and its neighbours, until a pass finds no more points. The main thread does not wait for it; the hull
// is first shown when the item has finished.
static void alcubierre_settle_item(void* context, int /*index*/)
{
	auto& job = *static_cast<AlcubierreLatticeJob*>(context);
	alcubierre_lattice_pass(job);
	job.cold = false;
	for (int pass = 0; pass < ALCUBIERRE_FIRST_SOLVE_PASSES; ++pass) {
		const int covered = alcubierre_covered_points(job);
		alcubierre_lattice_pass(job);
		if (alcubierre_covered_points(job) <= covered) {
			break;
		}
	}
}

static void alcubierre_submit_lattice(AlcubierreTransit& transit, AlcubierreLatticeJob& job, const vec3d& eye, int frame)
{
	alcubierre_fill_lattice_job(transit, job, eye, frame);
	job.submitted_frame = frame;
	job.submitted_us = timer_get_microseconds();
	job.in_flight = true;
	job.batch.run = job.cold ? alcubierre_settle_item : alcubierre_lattice_item;
	job.batch.context = &job;
	job.batch.count = job.cold ? 1 : ALCUBIERRE_LATTICE_MAX;
	alcubierre_pool().submit(job.batch);
}

static int Alcubierre_paused_frames = 0;        // lattice solves called while the game was paused
static int Alcubierre_paused_submissions = 0;   // jobs submitted during those frames (a first solve is the only reason)

static void alcubierre_note_paused_frame()
{
	++Alcubierre_paused_frames;
	if (Alcubierre_paused_frames % 60 == 0) {
		alcubierre_trace("paused: %d frames, %d lattice jobs submitted while paused\n", Alcubierre_paused_frames, Alcubierre_paused_submissions);
	}
}

static bool alcubierre_job_stalled(std::uint64_t submitted_us)
{
	return timer_get_microseconds() - submitted_us >= ALCUBIERRE_JOB_STALL_US;
}

// Takes the lattice job if it has finished and starts the next one from the current camera and clock; it does not wait
// for a job that is still running unless that job has stalled.
// `force_fresh` drops the old results (the transit was out of view) so the hull is drawn only from a new solve.
static void alcubierre_solve_lattice(AlcubierreTransit& transit, const vec3d& eye, int frame, bool force_fresh)
{
	AlcubierreLatticeJob& job = alcubierre_lattice_job(transit);
	alcubierre_update_optics_pose(transit);
	aw::Pool& pool = alcubierre_pool();
	if (force_fresh) {
		if (job.in_flight) {
			pool.wait(job.batch);
			job.in_flight = false;
		}
		job.have_results = false;
	}
	if (job.in_flight) {
		// The first solve runs on a worker and the hull stays hidden until it is done. Later jobs are not waited for:
		// the hull is drawn from the last results carried forward along their rate until the job is harvested, and the
		// main thread blocks only on a job that has stalled.
		if (job.have_results && alcubierre_job_stalled(job.submitted_us)) {
			pool.wait(job.batch);
		}
		if (job.batch.done()) {
			alcubierre_harvest_lattice(transit);
		}
	}
	// A paused game keeps drawing the same frame: the lattice it has is the one for that frame.
	if (!job.in_flight && !(Paused && job.have_results)) {
		if (Paused) {
			++Alcubierre_paused_submissions;
		}
		alcubierre_submit_lattice(transit, job, eye, frame);
	}
	if (Paused) {
		alcubierre_note_paused_frame();
	}
	alcubierre_extrapolate_samples(transit);

	bool any_image = false;
	for (auto& set : transit.optics) {
		set.any_image = false;
		for (const vec4& sample : set.samples) {
			set.any_image |= sample.xyzw.w > 0.0f;
		}
		any_image |= set.any_image;
	}
	transit.optics_solved = job.have_results;
	transit.dark_frames = any_image ? 0 : transit.dark_frames + 1;
}

// Diagnostics, ALCUBIERRE_MEASURE set: how far the trilinear lattice puts a hull point from where an exact solve of
// that point puts it, in pixels at the render resolution. Every fifth frame, 40 points spread through the hull box
// are solved exactly and compared with the lattice (all of it, and every second plane along the long axis, which
// is the lattice the hull used before it was refined). Points without an image on either side are not counted.
static bool alcubierre_measure_enabled()
{
	static const bool enabled = std::getenv("ALCUBIERRE_MEASURE") != nullptr;
	return enabled;
}

static double alcubierre_fraction(double value)
{
	return value - std::floor(value);
}

static constexpr int ALCUBIERRE_MEASURE_SHAPES = 7;
static const int Alcubierre_measure_nodes[ALCUBIERRE_MEASURE_SHAPES][3] = {{3, 3, 9}, {5, 3, 9}, {3, 5, 9}, {3, 3, 17}, {5, 5, 9}, {5, 5, 17}, {7, 7, 9}};

struct AlcubierreMeasureFrame {
	alc::Vec3 eye;
	alc::Vec3 observer;
	alc::Vec3 box_min;
	alc::Vec3 box_max;
	alc::Vec3 center;
	alc::Vec3 right;
	alc::Vec3 up;
	alc::Vec3 forward;
	alc::TraceOptions options;
	double pixel = 1.0;
};

// Error in pixels of a trilinear lattice of nx x ny x nz nodes, every node solved exactly now, at the box fractions
// (fx, fy, fz). Returns a negative value when a node or the test point has no image.
static double alcubierre_fresh_lattice_error(const AlcubierreTransit& transit, const AlcubierreMeasureFrame& frame,
	const alc::Vec3& seed, const alc::Vec3& truth, const alc::Vec3& exact_dir, const double (&fraction)[3],
	const int (&nodes)[3])
{
	int cell[3];
	double along[3];
	for (int axis = 0; axis < 3; ++axis) {
		const double scaled = fraction[axis] * (nodes[axis] - 1);
		cell[axis] = std::min(static_cast<int>(std::floor(scaled)), nodes[axis] - 2);
		along[axis] = scaled - cell[axis];
	}
	alc::Vec3 shown{0.0, 0.0, 0.0};
	for (int corner = 0; corner < 8; ++corner) {
		const int offset[3] = {corner & 1, (corner >> 1) & 1, (corner >> 2) & 1};
		double weight = 1.0;
		double node_fraction[3];
		for (int axis = 0; axis < 3; ++axis) {
			weight *= offset[axis] ? along[axis] : 1.0 - along[axis];
			node_fraction[axis] = static_cast<double>(cell[axis] + offset[axis]) / (nodes[axis] - 1);
		}
		const alc::Vec3 y{frame.box_min.x + (frame.box_max.x - frame.box_min.x) * node_fraction[0],
			frame.box_min.y + (frame.box_max.y - frame.box_min.y) * node_fraction[1],
			frame.box_min.z + (frame.box_max.z - frame.box_min.z) * node_fraction[2]};
		const alc::ImageSolution node = alc::solve_image(transit.field, transit.body, transit.clock, frame.observer, y,
			seed, frame.options);
		if (!node.found || !std::isfinite(node.apparent_distance)) {
			return -1.0;
		}
		const alc::Vec3 node_truth = frame.center + frame.right * y.x + frame.up * y.y + frame.forward * y.z;
		shown += (frame.eye + node.view_dir * node.apparent_distance - node_truth) * weight;
	}
	const alc::Vec3 direction = alc::normalized(truth + shown - frame.eye);
	return std::acos(std::clamp(alc::dot(direction, exact_dir), -1.0, 1.0)) / frame.pixel;
}

static void alcubierre_measure_interpolation(AlcubierreTransit& transit, const vec3d& eye)
{
	const auto& optics = transit.optics[0];
	if (!optics.any_image) {
		return;
	}
	const alc::Vec3 drift_shift = alcubierre_drift_shift(transit);
	const alc::Vec3 observer = alcubierre_to_vec(eye) - drift_shift;
	const alc::Vec3 box_min = alcubierre_to_vec(optics.box_min);
	const alc::Vec3 box_max = alcubierre_to_vec(optics.box_max);
	const alc::Vec3 right = alcubierre_to_vec(optics.right);
	const alc::Vec3 up = alcubierre_to_vec(optics.up);
	const alc::Vec3 forward = alcubierre_to_vec(optics.forward);
	const alc::Vec3 center = alcubierre_to_vec(optics.center);
	alc::TraceOptions options;
	options.wall_step = ALCUBIERRE_IMAGE_WALL_STEP;
	options.max_steps = ALCUBIERRE_LATTICE_MAX_STEPS;
	const double pixel = g3_get_hfov(Proj_fov) / std::max(1, gr_screen.max_w);
	const int steps[2] = {1, 2};
	double total[2] = {0.0, 0.0};
	double worst[2] = {0.0, 0.0};
	int counted[2] = {0, 0};
	int skipped = 0;
	double stale_total = 0.0;
	double shape_total[ALCUBIERRE_MEASURE_SHAPES] = {};
	double shape_worst[ALCUBIERRE_MEASURE_SHAPES] = {};
	int shape_counted[ALCUBIERRE_MEASURE_SHAPES] = {};
	double stale_worst = 0.0;
	int stale_counted = 0;
	for (int k = 0; k < 40; ++k) {
		const double fx = alcubierre_fraction(0.1 + k * 0.6180339887);
		const double fy = alcubierre_fraction(0.3 + k * 0.7548776662);
		const double fz = alcubierre_fraction(0.7 + k * 0.5698402910);
		const alc::Vec3 y{box_min.x + (box_max.x - box_min.x) * fx, box_min.y + (box_max.y - box_min.y) * fy,
			box_min.z + (box_max.z - box_min.z) * fz};
		const int nearest = (static_cast<int>(std::lround(fx * (ALCUBIERRE_LATTICE_X - 1))) * ALCUBIERRE_LATTICE_Y +
			static_cast<int>(std::lround(fy * (ALCUBIERRE_LATTICE_Y - 1)))) * ALCUBIERRE_LATTICE_Z +
			static_cast<int>(std::lround(fz * (ALCUBIERRE_LATTICE_Z - 1)));
		if (!alcubierre_prev_have(transit, 0, nearest)) {
			++skipped;
			continue;
		}
		const alc::ImageSolution exact = alc::solve_image(transit.field, transit.body, transit.clock, observer, y,
			alcubierre_prev_dir(transit, 0, nearest), options);
		if (!exact.found || !std::isfinite(exact.apparent_distance)) {
			++skipped;
			continue;
		}
		const alc::Vec3 truth = center + right * y.x + up * y.y + forward * y.z;
		const int node_x = static_cast<int>(std::lround(fx * (ALCUBIERRE_LATTICE_X - 1)));
		const int node_y = static_cast<int>(std::lround(fy * (ALCUBIERRE_LATTICE_Y - 1)));
		const int node_z = static_cast<int>(std::lround(fz * (ALCUBIERRE_LATTICE_Z - 1)));
		const alc::Vec3 node{box_min.x + (box_max.x - box_min.x) * node_x / (ALCUBIERRE_LATTICE_X - 1),
			box_min.y + (box_max.y - box_min.y) * node_y / (ALCUBIERRE_LATTICE_Y - 1),
			box_min.z + (box_max.z - box_min.z) * node_z / (ALCUBIERRE_LATTICE_Z - 1)};
		const alc::ImageSolution node_exact = alc::solve_image(transit.field, transit.body, transit.clock, observer, node,
			alcubierre_prev_dir(transit, 0, nearest), options);
		vec3d node_apparent;
		float node_g;
		const alc::Vec3 node_truth = center + right * node.x + up * node.y + forward * node.z;
		if (node_exact.found && std::isfinite(node_exact.apparent_distance) &&
			alcubierre_displace_point(optics, alcubierre_to_vec3d(node_truth), node_apparent, node_g, 1)) {
			const alc::Vec3 node_direction = alc::normalized(alcubierre_to_vec(node_apparent) - alcubierre_to_vec(eye));
			const double stale_error = std::acos(std::clamp(alc::dot(node_direction, node_exact.view_dir), -1.0, 1.0)) / pixel;
			stale_total += stale_error;
			stale_worst = std::max(stale_worst, stale_error);
			++stale_counted;
		}
		if (k % 2 == 0) {
			AlcubierreMeasureFrame frame;
			frame.eye = alcubierre_to_vec(eye);
			frame.observer = observer;
			frame.box_min = box_min;
			frame.box_max = box_max;
			frame.center = center;
			frame.right = right;
			frame.up = up;
			frame.forward = forward;
			frame.options = options;
			frame.pixel = pixel;
			const double fraction[3] = {fx, fy, fz};
			for (int shape = 0; shape < ALCUBIERRE_MEASURE_SHAPES; ++shape) {
				const double error = alcubierre_fresh_lattice_error(transit, frame, alcubierre_prev_dir(transit, 0, nearest), truth,
					exact.view_dir, fraction, Alcubierre_measure_nodes[shape]);
				if (error >= 0.0) {
					shape_total[shape] += error;
					shape_worst[shape] = std::max(shape_worst[shape], error);
					++shape_counted[shape];
				}
			}
		}
		for (int variant = 0; variant < 2; ++variant) {
			vec3d apparent;
			float g;
			if (!alcubierre_displace_point(optics, alcubierre_to_vec3d(truth), apparent, g, steps[variant])) {
				continue;
			}
			const alc::Vec3 direction = alc::normalized(alcubierre_to_vec(apparent) - alcubierre_to_vec(eye));
			const double error = std::acos(std::clamp(alc::dot(direction, exact.view_dir), -1.0, 1.0)) / pixel;
			total[variant] += error;
			worst[variant] = std::max(worst[variant], error);
			++counted[variant];
		}
	}
	alcubierre_trace("interpolation error, pixels: lattice %dx%dx%d mean %.3f worst %.3f (%d points) | every second plane (%dx%dx%d) mean %.3f worst %.3f (%d points) | lattice nodes against a fresh solve (age only) mean %.3f worst %.3f (%d nodes) | %d points had no image\n",
		ALCUBIERRE_LATTICE_X, ALCUBIERRE_LATTICE_Y, ALCUBIERRE_LATTICE_Z, counted[0] ? total[0] / counted[0] : 0.0, worst[0],
		counted[0], ALCUBIERRE_LATTICE_X, ALCUBIERRE_LATTICE_Y, (ALCUBIERRE_LATTICE_Z - 1) / 2 + 1,
		counted[1] ? total[1] / counted[1] : 0.0, worst[1], counted[1], stale_counted ? stale_total / stale_counted : 0.0, stale_worst,
		stale_counted, skipped);
	for (int shape = 0; shape < ALCUBIERRE_MEASURE_SHAPES; ++shape) {
		alcubierre_trace("fresh lattice %dx%dx%d mean %.3f worst %.3f (%d points)\n", Alcubierre_measure_nodes[shape][0],
			Alcubierre_measure_nodes[shape][1], Alcubierre_measure_nodes[shape][2],
			shape_counted[shape] ? shape_total[shape] / shape_counted[shape] : 0.0, shape_worst[shape], shape_counted[shape]);
	}
}

// Diagnostics, ALCUBIERRE_NODE_ERROR set: every fifth frame each lattice node that has an image is solved exactly for
// the current camera and clock and compared with the sample the hull would be drawn with. Reported as the angle
// at the camera between the two apparent positions in pixels at the render resolution, and as the difference of g.
// The trace line is written every 20 measured frames and holds the worst and the mean over those frames.
struct AlcubierreNodeError {
	double worst_px = 0.0;
	double total_px = 0.0;
	double worst_g = 0.0;
	long count = 0;
	int frames = 0;
};

static AlcubierreNodeError Alcubierre_node_error;

static bool alcubierre_node_error_enabled()
{
	static const bool enabled = std::getenv("ALCUBIERRE_NODE_ERROR") != nullptr;
	return enabled;
}

static void alcubierre_measure_nodes(AlcubierreTransit& transit, const vec3d& eye)
{
	const alc::Vec3 drift_shift = alcubierre_drift_shift(transit);
	const alc::Vec3 observer = alcubierre_to_vec(eye) - drift_shift;
	const alc::Vec3 eye_lab = alcubierre_to_vec(eye);
	alc::TraceOptions options;
	options.wall_step = ALCUBIERRE_IMAGE_WALL_STEP;
	options.max_steps = ALCUBIERRE_LATTICE_MAX_STEPS;
	const double pixel = g3_get_hfov(Proj_fov) / std::max(1, gr_screen.max_w);
	const alc::Vec3 centre = alcubierre_to_vec(transit.optics[0].center);
	const alc::Vec3 right = alcubierre_to_vec(transit.optics[0].right);
	const alc::Vec3 up = alcubierre_to_vec(transit.optics[0].up);
	const alc::Vec3 forward = alcubierre_to_vec(transit.optics[0].forward);
	const alc::Vec3 box_min = alcubierre_to_vec(transit.optics[0].box_min);
	const alc::Vec3 box_max = alcubierre_to_vec(transit.optics[0].box_max);
	for (int set = 0; set < ALCUBIERRE_IMAGE_SETS; ++set) {
		for (int index = 0; index < ALCUBIERRE_LATTICE_MAX; ++index) {
			if (!alcubierre_prev_have(transit, set, index)) {
				continue;
			}
			const int iz = index % ALCUBIERRE_LATTICE_Z;
			const int iy = (index / ALCUBIERRE_LATTICE_Z) % ALCUBIERRE_LATTICE_Y;
			const int ix = index / (ALCUBIERRE_LATTICE_Z * ALCUBIERRE_LATTICE_Y);
			const alc::Vec3 y{box_min.x + (box_max.x - box_min.x) * ix / (ALCUBIERRE_LATTICE_X - 1),
				box_min.y + (box_max.y - box_min.y) * iy / (ALCUBIERRE_LATTICE_Y - 1),
				box_min.z + (box_max.z - box_min.z) * iz / (ALCUBIERRE_LATTICE_Z - 1)};
			const alc::ImageSolution exact = alc::solve_image(transit.field, transit.body, transit.clock, observer, y,
				alcubierre_prev_dir(transit, set, index), options);
			if (!exact.found || !std::isfinite(exact.apparent_distance)) {
				continue;
			}
			const alc::Vec3 truth = centre + right * y.x + up * y.y + forward * y.z;
			const alc::Vec3 exact_point = observer + exact.view_dir * exact.apparent_distance + drift_shift;
			const vec4& sample = transit.optics[set].samples[index];
			const alc::Vec3 shown_point = truth + alc::Vec3{sample.xyzw.x, sample.xyzw.y, sample.xyzw.z};
			const double angle = std::acos(std::clamp(alc::dot(alc::normalized(shown_point - eye_lab),
				alc::normalized(exact_point - eye_lab)), -1.0, 1.0));
			const double px = angle / pixel;
			const double dg = std::fabs(static_cast<double>(sample.xyzw.w) - std::clamp(exact.g, 1.0 / 64.0, 64.0));
			auto& e = Alcubierre_node_error;
			e.worst_px = std::max(e.worst_px, px);
			e.total_px += px;
			e.worst_g = std::max(e.worst_g, dg);
			++e.count;
		}
	}
	auto& e = Alcubierre_node_error;
	if (++e.frames >= 20) {
		alcubierre_trace("node error: worst %.4f px mean %.4f px worst dg %.5f over %ld nodes\n", e.worst_px,
			e.count ? e.total_px / e.count : 0.0, e.worst_g, e.count);
		e = AlcubierreNodeError();
	}
}

struct AlcubierreTiming {
	double total_us = 0.0;
	double worst_us = 0.0;
	int frames = 0;
};

static void alcubierre_record_timing(AlcubierreTiming& timing, const char* label, double elapsed_us)
{
	if (!ALCUBIERRE_TIMING_LOG) {
		return;
	}
	timing.total_us += elapsed_us;
	timing.worst_us = std::max(timing.worst_us, elapsed_us);
	if (++timing.frames >= ALCUBIERRE_TIMING_PERIOD) {
		alcubierre_trace("timing %s mean %.3f ms worst %.3f ms over %d frames\n", label,
			timing.total_us / timing.frames / 1000.0, timing.worst_us / 1000.0, timing.frames);
		timing = AlcubierreTiming();
	}
}

static AlcubierreTiming Alcubierre_lattice_timing;
static AlcubierreTiming Alcubierre_process_timing;
static AlcubierreTiming Alcubierre_frame_timing;
static std::uint64_t Alcubierre_previous_frame_us = 0;

static bool alcubierre_field_quiet(const AlcubierreTransit& transit);
static bool alcubierre_uses_normal_pipeline(const AlcubierreTransit& transit);

// ALCUBIERRE_PASS_LOG: one trace line per transit and frame with the pass its ship is drawn in and its interior lighting.
static const bool Alcubierre_pass_log = std::getenv("ALCUBIERRE_PASS_LOG") != nullptr;

void shipfx_alcubierre_prepare_frame()
{
	if (Alcubierre_transits.empty()) {
		Alcubierre_previous_frame_us = 0;
		return;
	}
	static int frame = 0;
	++frame;
	const std::uint64_t start = timer_get_microseconds();
	const std::uint64_t cycles_start = alcubierre_perf::cycles_now();
	if (Alcubierre_previous_frame_us != 0) {
		alcubierre_record_timing(Alcubierre_frame_timing, "frame interval", static_cast<double>(start - Alcubierre_previous_frame_us));
	}
	Alcubierre_previous_frame_us = start;
	const AlcubierreFrustum frustum = alcubierre_camera_frustum();

	for (auto& transit_ptr : Alcubierre_transits) {
		auto& transit = *transit_ptr;
		const bool was_culled = transit.culled;
		transit.culled = alcubierre_swept_bubble_outside(transit, frustum);
		if (transit.visual_only) {
			continue;
		}
		alcubierre_update_optics_pose(transit);
		if (transit.culled) {
			for (auto& set : transit.optics) {
				set.any_image = false;
			}
			transit.optics_solved = transit.lattice_job && transit.lattice_job->ever_solved;
			continue;
		}
		alcubierre_solve_lattice(transit, Eye_position, frame, was_culled);
		if (Alcubierre_pass_log) {
			alcubierre_trace("pass transit %d mission %.3f clock %.3f field %s pipeline %s interior lights %d ambient %.3f ship active %d\n",
				transit.id, f2fl(Missiontime), transit.clock, alcubierre_field_quiet(transit) ? "flat" : "moving",
				alcubierre_uses_normal_pipeline(transit) ? "deferred" : "transit", transit.optics[0].interior_light_count,
				static_cast<double>(transit.optics[0].ambient_scale), transit.ship_active ? 1 : 0);
		}
		if (alcubierre_measure_enabled() && transit.optics_solved && frame % 5 == 0) {
			alcubierre_measure_interpolation(transit, Eye_position);
		}
		if (alcubierre_node_error_enabled() && transit.optics_solved && frame % 5 == 0) {
			alcubierre_measure_nodes(transit, Eye_position);
		}
	}
	alcubierre_record_timing(Alcubierre_lattice_timing, "lattice", static_cast<double>(timer_get_microseconds() - start));
	alcubierre_perf::add_cpu(alcubierre_perf::CPU_LATTICE, static_cast<double>(timer_get_microseconds() - start),
		cycles_start != 0 ? alcubierre_perf::cycles_now() - cycles_start : 0);
	if (ALCUBIERRE_TIMING_LOG && frame % ALCUBIERRE_TIMING_PERIOD == 0) {
		if (Alcubierre_job_count > 0) {
			alcubierre_trace("lattice jobs %d: mean latency %.3f ms, mean worker time %.3f ms, %d workers\n", Alcubierre_job_count,
				static_cast<double>(Alcubierre_job_latency_us) / Alcubierre_job_count / 1000.0,
				static_cast<double>(Alcubierre_job_work_us) / Alcubierre_job_count / 1000.0, alcubierre_pool().worker_count());
		}
		Alcubierre_job_latency_us = 0;
		Alcubierre_job_work_us = 0;
		Alcubierre_job_count = 0;
		if (Alcubierre_solved_points > 0) {
			alcubierre_trace("images: %d of %d solved lattice points had two images\n", Alcubierre_two_image_points,
				Alcubierre_solved_points);
		}
		Alcubierre_two_image_points = 0;
		Alcubierre_solved_points = 0;
	}
}
// ---- Hull illumination inside the bubble (MODEL.md section 7a, item 5) ---------------------------

extern SCP_vector<light> Lights;

struct AlcubierreSkyHit {
	alc::Vec3 sky;
	double g = 1.0;
	bool escaped = false;
};

static double alcubierre_luminance(const alc::Vec3& rgb)
{
	return 0.2126 * rgb.x + 0.7152 * rgb.y + 0.0722 * rgb.z;
}

static bool alcubierre_brighter_light(const AlcubierreLightSource& a, const AlcubierreLightSource& b)
{
	return alcubierre_luminance(a.color) > alcubierre_luminance(b.color);
}

// Lights outside the bubble as directions from its centre: directional lights first, then the brightest point
// lights treated as directional from their position, dimmed by the engine's point light falloff over the
// distance to the centre. Lights inside the bubble are not collected; the engine's own lights stay for them.
static int alcubierre_collect_lights(const alc::Vec3& centre, double r_in,
	AlcubierreLightSource (&out)[ALCUBIERRE_LIGHT_SOURCES_MAX])
{
	SCP_vector<AlcubierreLightSource> directional;
	SCP_vector<AlcubierreLightSource> points;
	for (const auto& source : Lights) {
		const alc::Vec3 color = alc::Vec3{source.r, source.g, source.b} * static_cast<double>(source.intensity);
		if (alcubierre_luminance(color) < 1.0e-4) {
			continue;
		}
		if (source.type == Light_Type::Directional) {
			directional.push_back({alc::normalized(alcubierre_to_vec(source.vec) * -1.0), color});
		} else if (source.type == Light_Type::Point) {
			const alc::Vec3 offset = alcubierre_to_vec(source.vec) - centre;
			const double distance = alc::length(offset);
			if (distance < r_in || distance < 1.0e-6) {
				continue;
			}
			const double reach = std::max(source.rada, source.radb);
			const double attenuation = reach > 0.0 ? 1.0 / (1.0 + 1.25 / reach * distance) : 1.0;
			points.push_back({offset / distance, color * attenuation});
		}
	}
	std::stable_sort(points.begin(), points.end(), alcubierre_brighter_light);
	int count = 0;
	for (const auto& source : directional) {
		if (count < ALCUBIERRE_LIGHT_SOURCES_MAX) {
			out[count++] = source;
		}
	}
	for (const auto& source : points) {
		if (count < ALCUBIERRE_LIGHT_SOURCES_MAX) {
			out[count++] = source;
		}
	}
	return count;
}

// Where the light that reaches the bubble centre from interior direction `direction` came from.
static AlcubierreSkyHit alcubierre_trace_sky(AlcubierreLightJob& job, const alc::Vec3& direction)
{
	job.traces.fetch_add(1, std::memory_order_relaxed);
	AlcubierreSkyHit hit;
	const alc::RayResult ray = alc::trace_backward(job.field, nullptr, job.clock, job.centre, direction, job.options);
	hit.escaped = ray.cls == alc::RayClass::Sky;
	hit.sky = ray.sky_dir;
	hit.g = std::clamp(ray.g, 1.0 / 64.0, 64.0);
	return hit;
}

// Finite-difference derivatives of the escape direction with respect to the interior direction, in the
// tangent plane of `direction`.
static bool alcubierre_sky_jacobian(AlcubierreLightJob& job, const alc::Vec3& direction, const AlcubierreSkyHit& here,
	alc::Vec3& j1, alc::Vec3& j2)
{
	const double step = 1.0e-4;
	alc::Vec3 e1, e2;
	alc::detail::tangent_basis(direction, e1, e2);
	const AlcubierreSkyHit a = alcubierre_trace_sky(job, alc::normalized(direction + e1 * step));
	const AlcubierreSkyHit b = alcubierre_trace_sky(job, alc::normalized(direction + e2 * step));
	if (!a.escaped || !b.escaped) {
		return false;
	}
	j1 = (a.sky - here.sky) / step;
	j2 = (b.sky - here.sky) / step;
	return true;
}

// Gauss-Newton on the interior direction whose backward ray escapes toward `target`.
static AlcubierreLightRoot alcubierre_solve_light_root(AlcubierreLightJob& job, const alc::Vec3& target, const alc::Vec3& seed)
{
	AlcubierreLightRoot root;
	alc::Vec3 direction = alc::normalized(seed);
	AlcubierreSkyHit here = alcubierre_trace_sky(job, direction);
	if (!here.escaped) {
		return root;
	}
	double miss = alc::length(here.sky - target);
	for (int iteration = 0; iteration < ALCUBIERRE_LIGHT_ITERATIONS && miss >= ALCUBIERRE_LIGHT_TOLERANCE; ++iteration) {
		alc::Vec3 j1, j2;
		if (!alcubierre_sky_jacobian(job, direction, here, j1, j2)) {
			return root;
		}
		const double a11 = alc::dot(j1, j1), a12 = alc::dot(j1, j2), a22 = alc::dot(j2, j2);
		const double det = a11 * a22 - a12 * a12;
		if (std::fabs(det) < 1.0e-24) {
			return root;
		}
		const alc::Vec3 residual = here.sky - target;
		const double b1 = -alc::dot(j1, residual), b2 = -alc::dot(j2, residual);
		double du1 = (b1 * a22 - b2 * a12) / det;
		double du2 = (a11 * b2 - a12 * b1) / det;
		const double length = std::sqrt(du1 * du1 + du2 * du2);
		if (length > 0.3) {
			du1 *= 0.3 / length;
			du2 *= 0.3 / length;
		}
		alc::Vec3 e1, e2;
		alc::detail::tangent_basis(direction, e1, e2);
		bool improved = false;
		double scale = 1.0;
		for (int backtrack = 0; backtrack < ALCUBIERRE_LIGHT_BACKTRACKS; ++backtrack) {
			const alc::Vec3 trial = alc::normalized(direction + e1 * (du1 * scale) + e2 * (du2 * scale));
			const AlcubierreSkyHit hit = alcubierre_trace_sky(job, trial);
			if (hit.escaped && alc::length(hit.sky - target) < miss) {
				direction = trial;
				here = hit;
				miss = alc::length(hit.sky - target);
				improved = true;
				break;
			}
			scale *= 0.5;
		}
		if (!improved) {
			break;
		}
	}
	if (miss >= ALCUBIERRE_LIGHT_TOLERANCE) {
		return root;
	}
	alc::Vec3 j1, j2;
	if (!alcubierre_sky_jacobian(job, direction, here, j1, j2)) {
		return root;
	}
	const double area = alc::length(alc::cross(j1, j2));
	root.found = true;
	root.direction = direction;
	root.g = here.g;
	root.magnification = area > 1.0 / ALCUBIERRE_MAGNIFICATION_MAX ? 1.0 / area : ALCUBIERRE_MAGNIFICATION_MAX;
	return root;
}

static bool alcubierre_same_direction(const alc::Vec3& a, const alc::Vec3& b)
{
	return std::acos(std::clamp(alc::dot(a, b), -1.0, 1.0)) < ALCUBIERRE_BRANCH_MERGE_ANGLE;
}

// Up to two interior directions for one light: the roots of the last job first (warm start), then, when a search is
// due, seeds at the light's own direction, its mirror image through the plane of the heading, and the heading axis.
static void alcubierre_solve_source(AlcubierreLightJob& job, int slot)
{
	const AlcubierreLightSource& source = job.sources[slot];
	AlcubierreLightTrack& track = job.tracks[slot];
	AlcubierreLightRoot (&roots)[2] = job.roots[slot];
	int count = 0;
	for (int k = 0; k < 2; ++k) {
		if (!track.have[k]) {
			continue;
		}
		const AlcubierreLightRoot root = alcubierre_solve_light_root(job, source.direction, track.root[k]);
		if (root.found && (count == 0 || !alcubierre_same_direction(root.direction, roots[0].direction))) {
			roots[count++] = root;
		}
	}
	if (count < 2 && (job.search[slot] || !track.searched)) {
		const alc::Vec3 heading = job.field.trajectory.heading;
		alc::Vec3 normal = alc::cross(heading, source.direction);
		if (alc::length(normal) < 1.0e-9) {
			alc::Vec3 e1, e2;
			alc::detail::tangent_basis(heading, e1, e2);
			normal = e1;
		}
		normal = alc::normalized(normal);
		const alc::Vec3 seeds[4] = {source.direction, source.direction - normal * (2.0 * alc::dot(source.direction, normal)),
			heading * -1.0, heading};
		// The first search tries every seed; later searches try the next one, so the cost per frame stays small.
		const int attempts = track.searched ? 1 : 4;
		track.searched = true;
		for (int attempt = 0; attempt < attempts && count < 2; ++attempt) {
			const alc::Vec3& seed = seeds[track.next_seed++ % 4];
			const AlcubierreLightRoot root = alcubierre_solve_light_root(job, source.direction, seed);
			if (root.found && (count == 0 || !alcubierre_same_direction(root.direction, roots[0].direction))) {
				roots[count++] = root;
			}
		}
	}
	for (int k = 0; k < 2; ++k) {
		track.have[k] = k < count;
		if (k < count) {
			track.root[k] = roots[k].direction;
		}
	}
	job.root_count[slot] = count;
}

// Luminance of M(g) times white for the light that arrives at the bubble centre from direction i of 64 spread
// evenly on the sphere; 0 when the ray does not escape to the sky.
static float alcubierre_ambient_direction(AlcubierreLightJob& job, int i)
{
	const double golden_angle = 2.399963229728653;
	const double y = 1.0 - 2.0 * (static_cast<double>(i) + 0.5) / ALCUBIERRE_AMBIENT_DIRECTIONS;
	const double ring = std::sqrt(std::max(0.0, 1.0 - y * y));
	const alc::Vec3 direction{std::cos(golden_angle * i) * ring, y, std::sin(golden_angle * i) * ring};
	const AlcubierreSkyHit hit = alcubierre_trace_sky(job, direction);
	if (!hit.escaped) {
		return 0.0f;
	}
	const std::array<double, 9> m = alc::spectral_matrix(hit.g);
	const alc::Vec3 rgb{std::max(0.0, m[0] + m[1] + m[2]), std::max(0.0, m[3] + m[4] + m[5]),
		std::max(0.0, m[6] + m[7] + m[8])};
	return static_cast<float>(alcubierre_luminance(rgb));
}

// Worker item: one light source (items below ALCUBIERRE_LIGHT_SOURCES_MAX) or one ambient direction.
static void alcubierre_light_item(void* context, int item)
{
	auto& job = *static_cast<AlcubierreLightJob*>(context);
	if (item < ALCUBIERRE_LIGHT_SOURCES_MAX) {
		if (item < job.source_count) {
			alcubierre_solve_source(job, item);
		} else {
			job.tracks[item] = AlcubierreLightTrack();
			job.root_count[item] = 0;
		}
		return;
	}
	const int i = item - ALCUBIERRE_LIGHT_SOURCES_MAX;
	const int offset = (i - job.ambient_first + ALCUBIERRE_AMBIENT_DIRECTIONS) % ALCUBIERRE_AMBIENT_DIRECTIONS;
	if (offset < job.ambient_count) {
		job.ambient_luminance[i] = alcubierre_ambient_direction(job, i);
	}
}

// The field is flat over the whole history window: light arrives unchanged and the engine's lights apply.
static bool alcubierre_field_quiet(const AlcubierreTransit& transit)
{
	if (transit.arriving) {
		return transit.clock >= transit.leg_end + alc::kHistoryWindow;
	}
	return transit.clock <= transit.field.trajectory.lead_time;
}

static vec3d alcubierre_light_color(const alc::Vec3& color, double g, double magnification)
{
	const std::array<double, 9> m = alc::spectral_matrix(g);
	vec3d out;
	out.xyz.x = static_cast<float>(std::max(0.0, (m[0] * color.x + m[1] * color.y + m[2] * color.z) * magnification));
	out.xyz.y = static_cast<float>(std::max(0.0, (m[3] * color.x + m[4] * color.y + m[5] * color.z) * magnification));
	out.xyz.z = static_cast<float>(std::max(0.0, (m[6] * color.x + m[7] * color.y + m[8] * color.z) * magnification));
	return out;
}

static AlcubierreTiming Alcubierre_light_timing;
static int Alcubierre_light_traces = 0;         // backward traces made for interior lighting since the last log
static int Alcubierre_light_sources_seen = 0;   // exterior lights taken, summed over transit-frames since the last log
static int Alcubierre_light_roots_found = 0;    // interior directions found for them
static int Alcubierre_light_transit_frames = 0;

static AlcubierreLightJob& alcubierre_light_job(AlcubierreTransit& transit)
{
	if (!transit.light_job) {
		transit.light_job = std::make_unique<AlcubierreLightJob>();
	}
	return *transit.light_job;
}

// The results of a finished lighting job: roots per light slot and the mean luminance of M(g) over the interior.
static void alcubierre_harvest_lights(AlcubierreTransit& transit)
{
	AlcubierreLightJob& job = *transit.light_job;
	job.in_flight = false;
	job.held_source_count = job.source_count;
	for (int slot = 0; slot < ALCUBIERRE_LIGHT_SOURCES_MAX; ++slot) {
		job.held_sources[slot] = job.sources[slot];
		job.held_count[slot] = job.root_count[slot];
		for (int k = 0; k < 2; ++k) {
			job.held_roots[slot][k] = job.roots[slot][k];
		}
	}
	double total = 0.0;
	for (const float luminance : job.ambient_luminance) {
		total += luminance;
	}
	transit.ambient_scale = static_cast<float>(std::min(total / ALCUBIERRE_AMBIENT_DIRECTIONS, ALCUBIERRE_MAGNIFICATION_MAX));
	job.have_results = true;
	Alcubierre_light_traces += job.traces.exchange(0, std::memory_order_relaxed);
}

static void alcubierre_fill_light_job(AlcubierreTransit& transit, AlcubierreLightJob& job, const AlcubierreLightSource (&sources)[ALCUBIERRE_LIGHT_SOURCES_MAX],
	int source_count, int frame)
{
	job.field = transit.field;
	job.clock = transit.clock;
	job.centre = alc::center(transit.field.trajectory, transit.clock);
	job.options.wall_step = ALCUBIERRE_LIGHT_WALL_STEP;
	job.options.max_steps = ALCUBIERRE_LIGHT_MAX_STEPS;
	for (int slot = 0; slot < ALCUBIERRE_LIGHT_SOURCES_MAX; ++slot) {
		// The engine has no stable identity for all point emitters. Only reuse a seed when the
		// previous direction at this slot is close; a newly ranked light otherwise starts fresh.
		if (slot >= job.source_count || slot >= source_count ||
		    alc::dot(job.sources[slot].direction, sources[slot].direction) < 0.98) {
			job.tracks[slot] = AlcubierreLightTrack();
		}
		job.sources[slot] = sources[slot];
		job.search[slot] = (frame + slot) % ALCUBIERRE_LIGHT_SEARCH_PERIOD == 0;
	}
	job.source_count = source_count;
	job.ambient_count = job.ambient_seeded ? ALCUBIERRE_AMBIENT_PER_FRAME : ALCUBIERRE_AMBIENT_DIRECTIONS;
	job.ambient_first = job.ambient_cursor;
	job.ambient_cursor = (job.ambient_cursor + job.ambient_count) % ALCUBIERRE_AMBIENT_DIRECTIONS;
	job.ambient_seeded = true;
}

// Flat field: every light reaches the hull unchanged (g = 1, no lensing), so the engine's lights are the interior
// lights. The hull is drawn in the transit pass, which does not carry the frame's light list.
static void alcubierre_apply_quiet_lights(AlcubierreTransit& transit, double r_in)
{
	const alc::Vec3 quiet_centre = alcubierre_to_vec(alcubierre_lab_center(transit));
	AlcubierreLightSource quiet_sources[ALCUBIERRE_LIGHT_SOURCES_MAX];
	const int quiet_count = std::min(alcubierre_collect_lights(quiet_centre, r_in, quiet_sources), ALCUBIERRE_INTERIOR_LIGHTS_MAX);
	for (auto& set : transit.optics) {
		set.interior_lit = true;
		set.interior_radius = static_cast<float>(r_in);
		set.ambient_scale = 1.0f;
		set.interior_light_count = quiet_count;
		for (int i = 0; i < quiet_count; ++i) {
			set.interior_lights[i].direction = alcubierre_to_vec3d(quiet_sources[i].direction);
			set.interior_lights[i].color = alcubierre_light_color(quiet_sources[i].color, 1.0, 1.0);
		}
	}
	transit.ambient_scale = 1.0f;
}

static void alcubierre_solve_interior_lighting(AlcubierreTransit& transit, int frame)
{
	const double r_in = transit.field.shape.inner();
	aw::Pool& pool = alcubierre_pool();
	if (alcubierre_field_quiet(transit)) {
		if (transit.light_job) {
			if (transit.light_job->in_flight) {
				pool.wait(transit.light_job->batch);
				transit.light_job->in_flight = false;
			}
			for (auto& track : transit.light_job->tracks) {
				track = AlcubierreLightTrack();
			}
			transit.light_job->have_results = false;
			transit.light_job->ambient_seeded = false;
		}
		alcubierre_apply_quiet_lights(transit, r_in);
		transit.ambient_scale = 1.0f;
		return;
	}

	AlcubierreLightJob& job = alcubierre_light_job(transit);
	if (job.in_flight) {
		if (job.have_results && alcubierre_job_stalled(job.submitted_us)) {
			pool.wait(job.batch);
		}
		if (job.batch.done()) {
			alcubierre_harvest_lights(transit);
		}
	}

	const alc::Vec3 centre_lab = alcubierre_to_vec(alcubierre_lab_center(transit));
	AlcubierreLightSource sources[ALCUBIERRE_LIGHT_SOURCES_MAX];
	const int source_count = alcubierre_collect_lights(centre_lab, r_in, sources);

	if (!job.in_flight && !(Paused && job.have_results)) {
		if (Paused) {
			++Alcubierre_paused_submissions;
		}
		alcubierre_fill_light_job(transit, job, sources, source_count, frame);
		job.submitted_frame = frame;
		job.submitted_us = timer_get_microseconds();
		job.in_flight = true;
		job.batch.run = alcubierre_light_item;
		job.batch.context = &job;
		job.batch.count = ALCUBIERRE_LIGHT_SOURCES_MAX + ALCUBIERRE_AMBIENT_DIRECTIONS;
		pool.submit(job.batch);
	}
	if (!job.have_results) {
		// Until the first solve is harvested the hull takes the engine's lights as if the field were flat.
		alcubierre_apply_quiet_lights(transit, r_in);
		return;
	}

	AlcubierreInteriorLight lights[ALCUBIERRE_INTERIOR_LIGHTS_MAX];
	int light_count = 0;
	for (int slot = 0; slot < job.held_source_count; ++slot) {
		for (int k = 0; k < job.held_count[slot] && light_count < ALCUBIERRE_INTERIOR_LIGHTS_MAX; ++k) {
			const AlcubierreLightRoot& root = job.held_roots[slot][k];
			lights[light_count].direction = alcubierre_to_vec3d(root.direction);
			lights[light_count].color = alcubierre_light_color(job.held_sources[slot].color, root.g, root.magnification);
			++light_count;
		}
	}
	Alcubierre_light_sources_seen += job.held_source_count;
	Alcubierre_light_roots_found += light_count;
	++Alcubierre_light_transit_frames;

	for (auto& set : transit.optics) {
		set.interior_lit = true;
		set.interior_radius = static_cast<float>(r_in);
		set.ambient_scale = transit.ambient_scale;
		set.interior_light_count = light_count;
		for (int i = 0; i < light_count; ++i) {
			set.interior_lights[i] = lights[i];
		}
	}
}

void shipfx_alcubierre_prepare_hull_lighting()
{
	if (Alcubierre_transits.empty()) {
		return;
	}
	static int frame = 0;
	++frame;
	const std::uint64_t start = timer_get_microseconds();
	const std::uint64_t cycles_start = alcubierre_perf::cycles_now();
	for (auto& transit : Alcubierre_transits) {
		if (transit->culled || !transit->optics_solved) {
			continue;
		}
		alcubierre_solve_interior_lighting(*transit, frame);
	}
	const double elapsed_us = static_cast<double>(timer_get_microseconds() - start);
	alcubierre_perf::add_cpu(alcubierre_perf::CPU_LIGHTING, elapsed_us, cycles_start != 0 ? alcubierre_perf::cycles_now() - cycles_start : 0);
	const int frames_before = Alcubierre_light_timing.frames;
	alcubierre_record_timing(Alcubierre_light_timing, "interior lighting", elapsed_us);
	if (ALCUBIERRE_TIMING_LOG && Alcubierre_light_timing.frames < frames_before && Alcubierre_light_transit_frames > 0) {
		alcubierre_trace("interior lighting: %.1f traces, %.2f exterior lights and %.2f interior directions per transit-frame\n",
			static_cast<double>(Alcubierre_light_traces) / Alcubierre_light_transit_frames,
			static_cast<double>(Alcubierre_light_sources_seen) / Alcubierre_light_transit_frames,
			static_cast<double>(Alcubierre_light_roots_found) / Alcubierre_light_transit_frames);
		Alcubierre_light_traces = 0;
		Alcubierre_light_sources_seen = 0;
		Alcubierre_light_roots_found = 0;
		Alcubierre_light_transit_frames = 0;
	}
}

// The hull is drawn once per image set; the set being queued is chosen here.
static int Alcubierre_image_set = 0;

void shipfx_alcubierre_set_image_set(int set)
{
	Alcubierre_image_set = std::clamp(set, 0, ALCUBIERRE_IMAGE_SETS - 1);
}

int shipfx_alcubierre_image_set()
{
	return Alcubierre_image_set;
}

void shipfx_alcubierre_tint(float g, float& red, float& green, float& blue)
{
	const alc::Vec3 shifted = alc::apply_spectrum(static_cast<double>(g), {red, green, blue});
	red = static_cast<float>(std::clamp(shifted.x, 0.0, 64.0));
	green = static_cast<float>(std::clamp(shifted.y, 0.0, 64.0));
	blue = static_cast<float>(std::clamp(shifted.z, 0.0, 64.0));
}

// While the field is flat (the departure charge, and the time after an arrival has completed) light reaches the
// ship unchanged, so it is drawn by the normal deferred pipeline with the frame's own lights, shadows and
// reflections and has no hull image. It is diverted to the transit pass once the field moves. The environment
// variable ALCUBIERRE_QUIET_FORWARD keeps the transit pass for a flat field.
static bool alcubierre_uses_normal_pipeline(const AlcubierreTransit& transit)
{
	static const bool keep_forward = std::getenv("ALCUBIERRE_QUIET_FORWARD") != nullptr;
	return !keep_forward && alcubierre_field_quiet(transit);
}

const AlcubierreHullOptics* shipfx_alcubierre_hull_optics(const WarpEffect* effect)
{
	if (!effect || !effect->isAlcubierre()) {
		return nullptr;
	}
	const int id = static_cast<const WE_Alcubierre*>(effect)->transitId();
	const auto* transit = alcubierre_find(id);
	return transit && transit->optics_solved && !alcubierre_uses_normal_pipeline(*transit) ? &transit->optics[Alcubierre_image_set] : nullptr;
}

const AlcubierreHullOptics* shipfx_alcubierre_arrived_hull_optics(const object* objp)
{
	for (const auto& transit : Alcubierre_transits) {
		if (transit->ship_active || !transit->arriving || !transit->optics_solved || alcubierre_uses_normal_pipeline(*transit)) {
			continue;
		}
		for (const auto& member : transit->members) {
			if (member.sig == objp->signature) {
				return &transit->optics[Alcubierre_image_set];
			}
		}
	}
	return nullptr;
}

bool shipfx_alcubierre_optics_active(const object* objp)
{
	if (Alcubierre_transits.empty() || objp->type != OBJ_SHIP) {
		return false;
	}
	for (const auto& transit : Alcubierre_transits) {
		if ((!transit->ship_active && !transit->arriving) || !transit->optics_solved || alcubierre_uses_normal_pipeline(*transit)) {
			continue;
		}
		for (const auto& member : transit->members) {
			if (member.sig == objp->signature) {
				return true;
			}
		}
	}
	return false;
}

// Thruster plume of a ship in a transit (MODEL.md section 7a). The plume follows thrust: the throttle ramps to zero
// over the departure charge, stays at zero while the field carries the ship (it is in free fall at rest in the
// bubble interior), and ramps back up after an arrival completes. The hot nozzle cools behind the throttle with an
// exponential time constant, so the plume is the larger of the throttle and the remaining heat. Lights on the hull
// (glow points, running lights, windows) are not part of the plume and are not scaled by it.
static double alcubierre_plume_throttle(const AlcubierreTransit& transit)
{
	if (transit.ship_active) {
		if (transit.arriving) {
			return 0.0;
		}
		const double u = std::clamp(transit.clock / ALCUBIERRE_ENGINE_RAMP, 0.0, 1.0);
		return 1.0 - alc::speed_fraction(u);
	}
	if (!transit.arriving) {
		return 0.0;
	}
	const double u = std::clamp((transit.clock - transit.leg_end) / ALCUBIERRE_ENGINE_RAMP, 0.0, 1.0);
	return alc::speed_fraction(u);
}

// 1 for a ship outside any transit.
float shipfx_alcubierre_plume_factor(const object* objp)
{
	if (Alcubierre_transits.empty()) {
		return 1.0f;
	}
	// A ship can sit in two transits at once (a finished arrival still ramping its engines, then a departure): the one
	// that carries it now wins, else the most recent.
	AlcubierreTransit* chosen = nullptr;
	for (auto& candidate : Alcubierre_transits) {
		bool member = false;
		for (const auto& handle : candidate->members) {
			member |= handle.sig == objp->signature;
		}
		if (member && (!chosen || candidate->ship_active || (!chosen->ship_active && candidate->id > chosen->id))) {
			chosen = candidate.get();
		}
	}
	if (chosen) {
		auto* transit = chosen;
		static SCP_unordered_map<int, int> traced_transit;
		auto& traced = traced_transit.try_emplace(objp->signature, -1).first->second;
		if (traced != transit->id) {
			traced = transit->id;
			alcubierre_trace("plume of signature %d follows transit %d (%s, ship active %d)\n", objp->signature, transit->id,
				transit->arriving ? "arrival" : "departure", transit->ship_active ? 1 : 0);
		}
		const double throttle = alcubierre_plume_throttle(*transit);
		if (transit->plume_heat < 0.0) {
			// A departing ship has been firing; an arriving one has been coasting inside the field.
			transit->plume_heat = transit->arriving ? 0.0 : 1.0;
			transit->plume_clock = transit->clock;
		}
		const double elapsed = std::clamp(transit->clock - transit->plume_clock, 0.0, 1.0);
		transit->plume_clock = std::max(transit->plume_clock, transit->clock);
		transit->plume_heat = std::max(throttle, transit->plume_heat * std::exp(-elapsed / ALCUBIERRE_NOZZLE_COOLING));
		return static_cast<float>(transit->plume_heat);
	}
	return 1.0f;
}

// Emitter layering against the fields in view (MODEL.md section 12). A point is behind a field when the camera ray to it
// enters the outer sphere of the field (section 6, step 1) before it reaches the point, within the history window; its
// light is then bent by that field. A point nearer than the entry is seen as it is.
static bool alcubierre_field_in_view(const AlcubierreTransit& transit, int own_transit)
{
	return transit.id != own_transit && !transit.culled && (transit.arriving || transit.clock > transit.field.trajectory.lead_time);
}

// Reuse the point-dependent ray and the field-dependent swept volume during classification.
struct AlcubierreEmitterRay {
	alc::Vec3 direction;
	double distance;
};

struct AlcubierreEmitterSweep {
	alc::Vec3 eye;
	alc::Vec3 segment_start;
	alc::Vec3 segment;
	alc::Vec3 offset;
	double segment_length2;
	double segment_dot_offset;
	double outer_radius;
};

static AlcubierreEmitterRay alcubierre_emitter_ray(const vec3d& world, const alc::Vec3& camera)
{
	const double distance = vm_vec_dist(&world, &Eye_position);
	if (distance < 1.0e-3) {
		return {{}, distance};
	}
	return {(alcubierre_to_vec(world) - camera) / distance, distance};
}

static AlcubierreEmitterSweep alcubierre_emitter_sweep(const AlcubierreTransit& transit, const alc::Vec3& camera)
{
	const auto& trajectory = transit.field.trajectory;
	const auto eye = camera - alcubierre_drift_shift(transit);
	const auto segment_start = alc::center(trajectory, transit.clock);
	const auto segment_end = alc::center(trajectory, transit.clock - alc::kHistoryWindow);
	const auto segment = segment_end - segment_start;
	const auto offset = eye - segment_start;
	return {eye, segment_start, segment, offset, alc::dot(segment, segment), alc::dot(segment, offset), transit.field.shape.outer()};
}

// Distance from the camera ray through world to the swept volume of the bubble, beyond which the ray cannot meet the field.
static bool alcubierre_ray_may_meet_field(const AlcubierreEmitterRay& ray, const AlcubierreEmitterSweep& sweep, double margin)
{
	if (ray.distance < 1.0e-3) {
		return false;
	}
	const double b = alc::dot(ray.direction, sweep.segment);
	const double direction_dot_offset = alc::dot(ray.direction, sweep.offset);
	const double denominator = sweep.segment_length2 - b * b;
	double s = denominator > 1.0e-6
		? std::clamp((b * sweep.segment_dot_offset - direction_dot_offset * sweep.segment_length2) / denominator, 0.0, ray.distance)
		: 0.0;
	const double u = sweep.segment_length2 > 1.0e-6
		? std::clamp((b * s + sweep.segment_dot_offset) / sweep.segment_length2, 0.0, 1.0)
		: 0.0;
	s = std::clamp(b * u - direction_dot_offset, 0.0, ray.distance);
	return alc::length((sweep.eye + ray.direction * s) - (sweep.segment_start + sweep.segment * u)) <= sweep.outer_radius + margin;
}

// True when the camera ray reaches the outer sphere of the field before it reaches the point, within the history window.
static bool alcubierre_point_behind_field(const AlcubierreTransit& transit, const AlcubierreEmitterRay& emitter,
	const AlcubierreEmitterSweep& sweep)
{
	if (!alcubierre_ray_may_meet_field(emitter, sweep, 0.0)) {
		return false;
	}
	alc::detail::Ray ray;
	ray.t = transit.clock;
	ray.x = sweep.eye;
	ray.p = -emitter.direction;
	double t_enter = 0.0;
	const double t_min = std::max(transit.clock - alc::kHistoryWindow, transit.clock - emitter.distance / transit.field.c);
	return alc::detail::find_exterior_entry(transit.field, ray, t_min, t_enter);
}

bool shipfx_alcubierre_light_crosses_field(const vec3d& world, int own_transit)
{
	const auto camera = alcubierre_to_vec(Eye_position);
	for (const auto& transit : Alcubierre_transits) {
		if (alcubierre_field_in_view(*transit, own_transit) &&
		    alcubierre_point_behind_field(*transit, alcubierre_emitter_ray(world, camera), alcubierre_emitter_sweep(*transit, camera))) {
			return true;
		}
	}
	return false;
}

int shipfx_alcubierre_classify_points(const vec3d* points, int count, float radius, int own_transit, int* straddle_transit)
{
	*straddle_transit = -1;
	if (count <= 0 || Alcubierre_transits.empty()) {
		return 1;
	}
	const auto first = std::find_if(Alcubierre_transits.begin(), Alcubierre_transits.end(),
		[own_transit](const auto& transit) { return alcubierre_field_in_view(*transit, own_transit); });
	if (first == Alcubierre_transits.end()) {
		return 1;
	}
	bool any_behind = false;
	const auto camera = alcubierre_to_vec(Eye_position);
	// Sprites sample at most nine points; leave room for other callers without allocating for the batcher's usual cases.
	std::array<AlcubierreEmitterRay, 9> local_rays;
	SCP_vector<AlcubierreEmitterRay> extra_rays;
	AlcubierreEmitterRay* rays = local_rays.data();
	if (count > static_cast<int>(local_rays.size())) {
		extra_rays.resize(count);
		rays = extra_rays.data();
	}
	for (int i = 0; i < count; ++i) {
		rays[i] = alcubierre_emitter_ray(points[i], camera);
	}
	for (auto it = first; it != Alcubierre_transits.end(); ++it) {
		const auto& transit = *it;
		if (!alcubierre_field_in_view(*transit, own_transit)) {
			continue;
		}
		const auto sweep = alcubierre_emitter_sweep(*transit, camera);
		bool near_field = false;
		for (int i = 0; i < count && !near_field; ++i) {
			near_field = alcubierre_ray_may_meet_field(rays[i], sweep, radius);
		}
		if (!near_field) {
			continue;
		}
		int behind = 0;
		for (int i = 0; i < count; ++i) {
			behind += alcubierre_point_behind_field(*transit, rays[i], sweep) ? 1 : 0;
		}
		if (behind == count) {
			any_behind = true;
		} else if (behind > 0) {
			*straddle_transit = transit->id;
			return 2;
		}
	}
	return any_behind ? 0 : 1;
}

int shipfx_alcubierre_visible_sprite_points(const vec3d& centre, float radius, vec3d* points)
{
	vec3d rel;
	vm_vec_sub(&rel, &centre, &Eye_position);
	const float x = vm_vec_dot(&rel, &Eye_matrix.vec.rvec);
	const float y = vm_vec_dot(&rel, &Eye_matrix.vec.uvec);
	const float z = vm_vec_dot(&rel, &Eye_matrix.vec.fvec);
	if (z <= 0.0f) {
		return 0;
	}
	double tan_x;
	double tan_y;
	alcubierre_view_tangents(tan_x, tan_y);
	const float half_x = static_cast<float>(tan_x) * z * 1.03f;
	const float half_y = static_cast<float>(tan_y) * z * 1.03f;
	const float x0 = std::max(x - radius, -half_x);
	const float x1 = std::min(x + radius, half_x);
	const float y0 = std::max(y - radius, -half_y);
	const float y1 = std::min(y + radius, half_y);
	if (x0 >= x1 || y0 >= y1) {
		return 0;
	}
	if (x0 == x - radius && x1 == x + radius && y0 == y - radius && y1 == y + radius) {
		return 0;
	}
	int count = 0;
	for (int row = 0; row < 3; ++row) {
		for (int column = 0; column < 3; ++column) {
			const float px = x0 + (x1 - x0) * 0.5f * static_cast<float>(column);
			const float py = y0 + (y1 - y0) * 0.5f * static_cast<float>(row);
			vec3d& point = points[count++];
			point = Eye_position;
			vm_vec_scale_add2(&point, &Eye_matrix.vec.rvec, px);
			vm_vec_scale_add2(&point, &Eye_matrix.vec.uvec, py);
			vm_vec_scale_add2(&point, &Eye_matrix.vec.fvec, z);
		}
	}
	return count;
}

static const AlcubierreTransit* alcubierre_departing_transit(const object* objp)
{
	if (!objp || objp->type != OBJ_SHIP) {
		return nullptr;
	}
	const auto& ship = Ships[objp->instance];
	const auto* effect = ship.warpout_effect.get();
	if (!effect || !effect->isAlcubierre() || !ship.flags[Ship::Ship_Flags::Depart_warp]) {
		return nullptr;
	}
	const auto* transit = alcubierre_find(static_cast<const WE_Alcubierre*>(effect)->transitId());
	return transit && transit->ship_active && !transit->arriving ? transit : nullptr;
}

bool shipfx_alcubierre_warpout_active(const object* objp)
{
	return alcubierre_departing_transit(objp) != nullptr;
}

bool shipfx_alcubierre_charging(const object* objp)
{
	const auto* transit = alcubierre_departing_transit(objp);
	return transit && transit->clock < transit->field.trajectory.lead_time;
}

void shipfx_alcubierre_trace_event(const char* text)
{
	alcubierre_trace("%s\n", text);
}

bool shipfx_alcubierre_has_transits()
{
	return !Alcubierre_transits.empty();
}

bool shipfx_alcubierre_has_fields()
{
	for (const auto& transit : Alcubierre_transits) {
		if (!transit->culled && (transit->arriving || transit->clock > transit->field.trajectory.lead_time)) {
			return true;
		}
	}
	return false;
}


// ---- Departed assembly: render-only proxy -------------------------------------------------------

static void alcubierre_snapshot_proxy(AlcubierreTransit& transit)
{
	const vec3d center = alcubierre_lab_center(transit);
	for (const auto& handle : transit.members) {
		auto* objp = handle.objp_or_null();
		if (!objp || objp->type != OBJ_SHIP) {
			continue;
		}
		auto& member_ship = Ships[objp->instance];
		const auto& ship_class = Ship_info[member_ship.ship_info_index];
		if (member_ship.model_instance_num < 0 || ship_class.model_num < 0) {
			continue;
		}
		AlcubierreProxyPart part;
		part.model_num = ship_class.model_num;
		part.orient = objp->orient;
		vm_vec_sub(&part.offset, &objp->pos, &center);
		part.insignia_bitmap = ship_render_get_insignia(objp, &member_ship);
		part.no_lighting = ship_class.flags[Ship::Info_Flags::No_lighting] || member_ship.flags[Ship::Ship_Flags::Render_without_light];
		part.uses_team_colors = ship_class.uses_team_colors && !member_ship.flags[Ship::Ship_Flags::Render_without_miscmap];
		part.team_name = member_ship.team_name;
		part.secondary_team_name = member_ship.secondary_team_name;
		part.team_change_timestamp = member_ship.team_change_timestamp;
		part.team_change_time = member_ship.team_change_time;

		part.model_instance_num = model_create_instance(-1, part.model_num);
		auto* source = model_get_instance(member_ship.model_instance_num);
		auto* copy = model_get_instance(part.model_instance_num);
		const auto* pm = model_get(part.model_num);
		if (source && copy && pm) {
			copy->texture_replace = source->texture_replace;
			for (int i = 0; i < pm->n_models; ++i) {
				copy->submodel[i] = source->submodel[i];
			}
		}
		transit.proxies.push_back(std::move(part));
	}
}

bool shipfx_alcubierre_has_proxies()
{
	for (const auto& transit : Alcubierre_transits) {
		if (!transit->ship_active && !transit->proxies.empty() && transit->optics_solved) {
			return true;
		}
	}
	return false;
}

void shipfx_alcubierre_queue_proxies(model_draw_list* scene)
{
	for (auto& transit : Alcubierre_transits) {
		const auto& optics = transit->optics[Alcubierre_image_set];
		if (transit->ship_active || transit->proxies.empty() || !transit->optics_solved || !optics.any_image) {
			continue;
		}
		for (const auto& part : transit->proxies) {
			vec3d position;
			vm_vec_add(&position, &optics.center, &part.offset);

			model_render_params render_info;
			uint64_t render_flags = MR_NORMAL | MR_FULL_DETAIL;
			if (part.no_lighting) {
				render_flags |= MR_NO_LIGHTING;
			}
			render_info.set_flags(render_flags);
			render_info.set_insignia_bitmap(part.insignia_bitmap);
			render_info.set_hull_optics(&optics);
			if (const auto* pmi = model_get_instance(part.model_instance_num)) {
				render_info.set_replacement_textures(pmi->texture_replace);
			}
			if (part.uses_team_colors) {
				team_color model_team_color;
				if (model_get_team_color(&model_team_color, part.team_name, part.secondary_team_name,
					part.team_change_timestamp, part.team_change_time)) {
					render_info.set_team_color(model_team_color);
				}
			}
			model_render_queue(&render_info, scene, part.model_num, part.model_instance_num, &part.orient, &position);
		}
	}
}

static void alcubierre_buffer_fill_view(const AlcubierreTransit& transit, AlcubierreBubbleView& view);

// ---- Background lensing view (MODEL.md section 6) -----------------------------------------------

bool shipfx_alcubierre_bubble_view(int transit_id, AlcubierreBubbleView& view)
{
	const auto* transit = alcubierre_find(transit_id);
	if (!transit || transit->culled) {
		return false;
	}
	const auto& trajectory = transit->field.trajectory;
	// During the departure charge v_s is 0 over the whole history window: flat spacetime, nothing to lens.
	if (!transit->arriving && transit->clock <= trajectory.lead_time) {
		return false;
	}
	const vec3d anchor_lab = alcubierre_to_vec3d(trajectory.anchor + alcubierre_drift_shift(*transit));
	vec3d relative;
	vm_vec_sub(&relative, &anchor_lab, &View_position);
	vm_vec_rotate(&view.anchor, &relative, &Eye_matrix);
	vm_vec_rotate(&view.heading, &transit->heading.vec.fvec, &Eye_matrix);
	vm_vec_rotate(&view.right, &transit->heading.vec.rvec, &Eye_matrix);
	vm_vec_rotate(&view.up, &transit->heading.vec.uvec, &Eye_matrix);
	const vec3d unit_x = {{{1.0f, 0.0f, 0.0f}}};
	const vec3d unit_y = {{{0.0f, 1.0f, 0.0f}}};
	const vec3d unit_z = {{{0.0f, 0.0f, 1.0f}}};
	vm_vec_unrotate(&view.view_x, &unit_x, &Eye_matrix);
	vm_vec_unrotate(&view.view_y, &unit_y, &Eye_matrix);
	vm_vec_unrotate(&view.view_z, &unit_z, &Eye_matrix);
	view.radius = static_cast<float>(transit->field.shape.radius);
	view.light_speed = static_cast<float>(transit->field.c);
	view.time = static_cast<float>(transit->clock);
	view.lead_time = static_cast<float>(trajectory.lead_time);
	view.leg_time = static_cast<float>(trajectory.leg_time);
	view.peak_speed = static_cast<float>(trajectory.peak_speed);
	view.history = static_cast<float>(alc::kHistoryWindow);
	view.arriving = transit->arriving;

	// The carrying quad sits at the nearest depth the swept bubble can reach, so scene geometry in front
	// of the whole swept volume is never lensed.
	const double r_out = transit->field.shape.outer();
	const double offset_now = alc::center_offset(trajectory, transit->clock);
	const double offset_old = alc::center_offset(trajectory, transit->clock - alc::kHistoryWindow);
	const float z_now = view.anchor.xyz.z + view.heading.xyz.z * static_cast<float>(offset_now);
	const float z_old = view.anchor.xyz.z + view.heading.xyz.z * static_cast<float>(offset_old);
	// The plane must stay clear of the near clip plane: a quad placed exactly on it is clipped away by rounding in
	// the clip-space depth, which is what happens to the bubble of an observer inside it.
	const float nearest_plane = Min_draw_distance + 1.0f;
	view.depth_plane = std::max(nearest_plane, std::min(z_now, z_old) - static_cast<float>(r_out));
	if (!transit->visual_only && !transit->noninteractive) {
		alcubierre_buffer_fill_view(*transit, view);
	}
	return true;
}

// ---- Mechanics of nearby matter (MODEL.md section 8) ---------------------------------------------

static bool alcubierre_is_transit_member(const object* target)
{
	return shipfx_alcubierre_owns_dock_member(target);
}

bool shipfx_alcubierre_owns_dock_member(const object* objp)
{
	return objp && std::any_of(Alcubierre_transits.cbegin(), Alcubierre_transits.cend(), [objp](const auto& transit) {
		return transit->ship_active && std::any_of(transit->members.cbegin(), transit->members.cend(),
			[objp](const auto& member) { return member.sig == objp->signature; });
	});
}

// A ship that is dying stays a target for the wall's motion (it is carried and turned like any hull), but takes no more damage
// from it: the tide has no hit left for a hull that is already being destroyed.
static bool alcubierre_is_wreck(const object* target)
{
	return target->type == OBJ_SHIP && Ships[target->instance].flags[Ship::Ship_Flags::Dying];
}

// Near passes of ships are visual only. Keep ordinary hull contacts and the
// separate automatic buffer interception; never displace a ship indirectly
// through a docked assembly's legacy tide response, either.
static bool alcubierre_can_affect(const object* target)
{
	if (target->type == OBJ_SHIP || target->dock_list || target->flags[Object::Object_Flags::Should_be_dead] || !target->flags[Object::Object_Flags::Collides] ||
	    target->flags[Object::Object_Flags::Invulnerable]) {
		return false;
	}
	switch (target->type) {
		case OBJ_WEAPON:
		case OBJ_DEBRIS:
		case OBJ_ASTEROID:
			return true;
		default:
			return false;
	}
}

static void alcubierre_damage(object* target, object* source, float damage)
{
	switch (target->type) {
		case OBJ_ASTEROID:
			asteroid_hit(target, nullptr, nullptr, damage, nullptr);
			break;
		case OBJ_DEBRIS:
			debris_hit(target, source, &target->pos, damage, nullptr);
			break;
		case OBJ_WEAPON: {
			auto& wp = Weapons[target->instance];
			if (Weapon_info[wp.weapon_info_index].weapon_hitpoints > 0) {
				target->hull_strength -= damage;
				if (target->hull_strength <= 0.0f) {
					wp.lifeleft = std::min(wp.lifeleft, 0.001f);
					wp.weapon_flags.set(Weapon::Weapon_Flags::Begun_detonation);
					wp.weapon_flags.set(Weapon::Weapon_Flags::Destroyed_by_weapon);
				}
			}
			break;
		}
		default:
			break;
	}
}

static float alcubierre_hull_maximum(const object* target)
{
	if (target->type == OBJ_SHIP) {
		return Ships[target->instance].ship_max_hull_strength;
	}
	return std::max(target->hull_strength, 1.0f);
}

// Does the swept bubble reach a point that moves from `last_pos` to `pos` (lab frame) during [t0, t1]?
static bool alcubierre_reaches_path(const AlcubierreTransit& transit, const vec3d& last_pos, const vec3d& pos, double t0, double t1,
	double extent)
{
	const alc::Vec3 x0 = alcubierre_to_vec(last_pos) - alcubierre_to_vec(transit.drift) * (t0 - transit.ref_time);
	const alc::Vec3 x1 = alcubierre_to_vec(pos) - alcubierre_to_vec(transit.drift) * (t1 - transit.ref_time);
	const alc::Vec3 r0 = x0 - alc::center(transit.field.trajectory, t0);
	const alc::Vec3 r1 = x1 - alc::center(transit.field.trajectory, t1);
	const alc::Vec3 segment = r1 - r0;
	const double length_squared = alc::dot(segment, segment);
	const double u = length_squared > 0.0 ? std::clamp(-alc::dot(r0, segment) / length_squared, 0.0, 1.0) : 0.0;
	const double closest = alc::length(r0 + segment * u);
	return closest < transit.field.shape.outer() + extent + 1.0;
}

// A brace, solid hit or the leg endpoint can cut the transit short. Use the
// target's pose at that same fraction of this simulation step, not its full-frame endpoint.
static vec3d alcubierre_target_prefix_end(const object* target, double elapsed, double frame_step)
{
	const float fraction = frame_step > 0.0 ? static_cast<float>(std::clamp(elapsed / frame_step, 0.0, 1.0)) : 0.0f;
	return target->last_pos + (target->pos - target->last_pos) * fraction;
}

static void alcubierre_add_velocity(object* target, const alc::Vec3& dv)
{
	const vec3d change = alcubierre_to_vec3d(dv);
	target->phys_info.vel += change;
	if (target->type == OBJ_SHIP) {
		target->phys_info.desired_vel += change;
		vm_vec_rotate(&target->phys_info.prev_ramp_vel, &target->phys_info.vel, &target->orient);
	}
}

static void alcubierre_rotate_orientation(object* target, const alc::Vec3& rotation)
{
	const double angle = alc::length(rotation);
	if (angle < 1.0e-9) {
		return;
	}
	const alc::Vec3 axis = rotation / angle;
	const double cs = std::cos(angle), sn = std::sin(angle);
	vec3d* axes[3] = {&target->orient.vec.rvec, &target->orient.vec.uvec, &target->orient.vec.fvec};
	for (auto* axis_vec : axes) {
		const alc::Vec3 a = alcubierre_to_vec(*axis_vec);
		const alc::Vec3 rotated = a * cs + alc::cross(axis, a) * sn + axis * (alc::dot(axis, a) * (1.0 - cs));
		*axis_vec = alcubierre_to_vec3d(rotated);
	}
	vm_orthogonalize_matrix(&target->orient);
}

// ---- Static metric buffer (MODEL.md section 13) -----------------------------------------------------

constexpr double ALCUBIERRE_BUFFER_PREDICT_WINDOW = 1.5;   // s ahead the wall is looked for
constexpr double ALCUBIERRE_BUFFER_PREDICT_STEP = 0.1;     // s between samples of the predicted wall path
constexpr double ALCUBIERRE_BUFFER_PREDICT_PERIOD = 0.1;   // s between two prediction passes
constexpr double ALCUBIERRE_BUFFER_PREDICT_MIN_SPEED = 100.0; // u/s below which a wall is not a hazard (0.05 c)
constexpr double ALCUBIERRE_BUFFER_HISTORY_SPAN = alc::kHistoryWindow;   // s of defender positions kept for the lens: the whole trace window
constexpr int ALCUBIERRE_BUFFER_DENSE_SAMPLES = alc::kBufferDenseSamples;  // dense reads of the matched flow, from which the lens's ages are placed
constexpr double ALCUBIERRE_BUFFER_DENSE_STEP = alc::kBufferDenseStep;     // s between them: the samples cover the history window
constexpr double ALCUBIERRE_BUFFER_RADIUS_FACTOR = 1.35;   // R_D = factor * hull radius, as for a transit
constexpr double ALCUBIERRE_BUFFER_DROPOUT_STRENGTH = 0.5; // an attacker whose hull centre is inside r_in(D) while s is above this drops out
constexpr double ALCUBIERRE_BUFFER_NONFINITE_DEMAND = 1.0e30;
constexpr int ALCUBIERRE_TIDE_CELLS_PER_AXIS = 4;          // cells of the hull along each axis, at most
constexpr int ALCUBIERRE_TIDE_CELLS_PER_FRAME = 256;       // cells integrated in one frame, at most
constexpr double ALCUBIERRE_TIDE_CATCHUP_MAX = 0.5;        // s of a cell's reach integrated at once when the budget skipped it before
constexpr int ALCUBIERRE_LETHAL_RETRIES = 4;               // times a killing hit is repeated while the target is still alive

static_assert((ALCUBIERRE_BUFFER_DENSE_SAMPLES - 1) * ALCUBIERRE_BUFFER_DENSE_STEP < alc::kHistoryWindow + 1.0e-9 &&
		(ALCUBIERRE_BUFFER_DENSE_SAMPLES - 1) * ALCUBIERRE_BUFFER_DENSE_STEP > alc::kHistoryWindow - 1.0e-9,
	"the dense reads of the matched flow span the history window of the lens");

// Whether the player's own ship braces by itself when the wall of a transit is predicted to reach it (the same prediction as
// for AI ships). The control and the sexp work either way; a sexp that sets the ship's auto-bracing overrides this.
static bool Alcubierre_player_auto_brace = true;

// coverity[GLOBAL_INIT_ORDER] -- safe; OptionBuilder::finish() uses Meyers singleton
static auto PlayerAutoBraceOption __UNUSED = options::OptionBuilder<bool>("Game.AlcubierreAutoBrace",
	std::pair<const char*, int>{"Automatic Metric Buffer", -1},
	std::pair<const char*, int>{"Let your ship brace its metric buffer by itself when a warp wall is about to reach it, as AI ships do. The brace control works either way.", -1})
	.category(std::make_pair("Game", 1824))
	.level(options::ExpertLevel::Advanced)
	.default_val(true)
	.bind_to(&Alcubierre_player_auto_brace)
	.importance(40)
	.flags({options::OptionFlags::AlcubierreInterface})
	.finish();

// Buffer events go to the engine log and, for the test missions, to the file named by ALCUBIERRE_TRACE_FILE.
static void alcubierre_buffer_log(const char* format, ...)
{
	char text[512];
	va_list args;
	va_start(args, format);
	vsnprintf(text, sizeof(text), format, args);
	va_end(args);
	mprintf(("%s", text));
	alcubierre_trace("%s", text);
}

static double alcubierre_now()
{
	if (alcubierre_active_fixed_step() > 0.0) {
		return Alcubierre_fixed_clock;
	}
	return static_cast<double>(f2fl(Missiontime));
}

static bool alcubierre_buffer_enabled()
{
	return !(Game_mode & GM_MULTIPLAYER);
}

static bool alcubierre_buffer_state_current(const AlcubierreBufferState& state, const object* objp)
{
	return objp && objp->type == OBJ_SHIP && state.object.sig == objp->signature &&
	       state.subsystem_generation == ship_subsystem_generation(&Ships[objp->instance]);
}

static AlcubierreBufferState* alcubierre_buffer_find(const object* objp)
{
	for (auto& state : Alcubierre_buffers) {
		if (alcubierre_buffer_state_current(state, objp)) {
			return &state;
		}
	}
	return nullptr;
}

static AlcubierreBufferState& alcubierre_buffer_state_for(object* objp)
{
	if (auto* state = alcubierre_buffer_find(objp)) {
		return *state;
	}
	Alcubierre_buffers.emplace_back();
	auto& state = Alcubierre_buffers.back();
	state.object = object_h(objp);
	state.subsystem_generation = ship_subsystem_generation(&Ships[objp->instance]);
	state.auto_brace = objp != Player_obj;
	return state;
}

// Turn-on and turn-off factor of the buffer at mission time `now`: 0 when it is not up.
static double alcubierre_buffer_factor(const AlcubierreBufferState& state, double now)
{
	return alc::buffer_ramp(now - state.t_on) * (1.0 - alc::buffer_ramp(now - state.t_off));
}

// Bracing is tied to the drive: a ship must have a working engine subsystem.
static bool alcubierre_buffer_has_engine(ship* shipp)
{
	for (auto* ss = GET_FIRST(&shipp->subsys_list); ss != END_OF_LIST(&shipp->subsys_list); ss = GET_NEXT(ss)) {
		if (ss->system_info->type == SUBSYSTEM_ENGINE && ss->max_hits > 0.0f) {
			return true;
		}
	}
	return false;
}

// The ship and every object docked to it, directly or through other docked objects, the ship first.
static void alcubierre_collect_assembly(const object* objp, SCP_vector<const object*>& assembly)
{
	assembly.clear();
	assembly.push_back(objp);
	for (size_t i = 0; i < assembly.size(); ++i) {
		for (const auto* link = assembly[i]->dock_list; link; link = link->next) {
			if (std::find(assembly.begin(), assembly.end(), link->docked_objp) == assembly.end()) {
				assembly.push_back(link->docked_objp);
			}
		}
	}
}

// The radius of the hull that the buffer has to contain: that of the ship, or for a ship with docked partners the radius about
// the ship's own position of the whole assembly (every member inside r_in(D), as for the bubble of a docked transit).
static float alcubierre_buffer_hull_radius(const object* objp)
{
	float radius = objp->radius;
	if (!objp->dock_list) {
		return radius;
	}
	SCP_vector<const object*> assembly;
	alcubierre_collect_assembly(objp, assembly);
	for (const auto* member : assembly) {
		radius = std::max(radius, vm_vec_dist(&member->pos, &objp->pos) + member->radius);
	}
	return radius;
}

// The brace is possible: the class has a buffer, the same engine gate as warping, not in a transit of its own.
static bool alcubierre_buffer_available(object* objp)
{
	if (!alcubierre_buffer_enabled() || objp->type != OBJ_SHIP || objp->flags[Object::Object_Flags::Should_be_dead]) {
		return false;
	}
	auto* shipp = &Ships[objp->instance];
	const auto& sip = Ship_info[shipp->ship_info_index];
	if (!sip.alcubierre_buffer || !std::isfinite(sip.alcubierre_buffer_capacity) || sip.alcubierre_buffer_capacity <= 0.0f) {
		return false;
	}
	if (!(objp->radius > 0.0f) || !std::isfinite(objp->radius)) {
		return false;
	}
	if (shipp->flags[Ship::Ship_Flags::Dying] || shipp->flags[Ship::Ship_Flags::Depart_warp] || shipp->is_arriving()) {
		return false;
	}
	if (alcubierre_is_transit_member(objp)) {
		return false;
	}
	if (!alcubierre_buffer_has_engine(shipp)) {
		if (std::find(Alcubierre_engineless_logged.begin(), Alcubierre_engineless_logged.end(), objp->signature) ==
			Alcubierre_engineless_logged.end()) {
			Alcubierre_engineless_logged.push_back(objp->signature);
			alcubierre_buffer_log("Alcubierre buffer: %s has no engine subsystem and cannot brace\n", shipp->ship_name);
		}
		return false;
	}
	return ship_engine_ok_to_warp_unbuffered(shipp) != 0;
}

// The wall of this transit is on the hull: its shell is within a hull radius of the ship's centre.
static bool alcubierre_wall_on_hull(const AlcubierreTransit& transit, const object* objp)
{
	if (!transit.interacts()) {
		return false;
	}
	const alc::Vec3 relative = alcubierre_to_vec(objp->pos) - alcubierre_to_vec(transit.drift) * (transit.clock - transit.ref_time) -
		alc::center(transit.field.trajectory, transit.clock);
	return alc::length(relative) < transit.field.shape.outer() + alcubierre_buffer_hull_radius(objp);
}

// A new brace is refused while a wall that was on the hull when the last one ended is still on it.
static bool alcubierre_buffer_wall_blocked(AlcubierreBufferState& state, const object* objp)
{
	for (size_t i = 0; i < state.blocked_transits.size();) {
		const auto* transit = alcubierre_find(state.blocked_transits[i]);
		if (!transit || !alcubierre_wall_on_hull(*transit, objp)) {
			state.blocked_transits.erase(state.blocked_transits.begin() + i);
			continue;
		}
		return true;
	}
	return false;
}

// The elapsed time of the turn-on ramp at which it has reached `factor` (0 to 1).
static double alcubierre_buffer_ramp_elapsed(double factor)
{
	double lo = 0.0, hi = alc::kBufferRamp;
	for (int i = 0; i < 40; ++i) {
		const double mid = 0.5 * (lo + hi);
		if (alc::buffer_ramp(mid) < factor) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	return 0.5 * (lo + hi);
}

bool shipfx_alcubierre_buffer_blocks_warp(const ship* shipp)
{
	if (Alcubierre_buffers.empty() || !shipp || shipp->objnum < 0) {
		return false;
	}
	const double now = alcubierre_now();
	for (const auto& state : Alcubierre_buffers) {
		auto* objp = state.object.objp_or_null();
		if (alcubierre_buffer_state_current(state, objp) && &Ships[objp->instance] == shipp) {
			return state.braced || now < state.lockout_until;
		}
	}
	return false;
}

bool shipfx_alcubierre_buffer_brace(object* objp)
{
	if (!objp || !alcubierre_buffer_available(objp)) {
		return false;
	}
	auto& state = alcubierre_buffer_state_for(objp);
	const double now = alcubierre_now();
	if (state.braced || now < state.lockout_until || now < state.cooldown_until || alcubierre_buffer_wall_blocked(state, objp)) {
		return false;
	}
	// A brace that starts while the turn-off of the last one is still running continues from the present factor.
	const double carried = alcubierre_buffer_factor(state, now);
	state.braced = true;
	state.t_on = carried > 0.0 ? now - alcubierre_buffer_ramp_elapsed(carried) : now;
	state.t_off = ALCUBIERRE_BUFFER_NEVER;
	state.strength = 1.0;
	state.demand = 0.0;
	state.demand_peak = 0.0;
	state.flow_peak = 0.0;
	state.overloaded = false;
	state.history.clear();
	const auto& sip = Ship_info[Ships[objp->instance].ship_info_index];
	alcubierre_buffer_log("Alcubierre buffer: brace %s at %.3f s, capacity %.2f, duration %.2f s\n", Ships[objp->instance].ship_name, now,
		sip.alcubierre_buffer_capacity, sip.alcubierre_buffer_duration);
	return true;
}

// `punish` false: the end is the ship's own choice (a sexp release), so neither the lockout of an overload nor the cooldown applies.
static void alcubierre_buffer_end(AlcubierreBufferState& state, const char* reason, bool punish = true)
{
	auto* objp = state.object.objp_or_null();
	if (!state.braced) {
		return;
	}
	const double now = alcubierre_now();
	state.braced = false;
	state.t_off = now;
	state.blocked_transits.clear();
	if (objp && objp->type == OBJ_SHIP) {
		const auto& ended_sip = Ship_info[Ships[objp->instance].ship_info_index];
		if (punish) {
			state.cooldown_until = now + ended_sip.alcubierre_buffer_cooldown;
			for (const auto& transit : Alcubierre_transits) {
				if (alcubierre_wall_on_hull(*transit, objp)) {
					state.blocked_transits.push_back(transit->id);
				}
			}
		}
	}
	const char* name = objp && objp->type == OBJ_SHIP ? Ships[objp->instance].ship_name : "?";
	if (punish && state.overloaded && objp && objp->type == OBJ_SHIP) {
		const auto& sip = Ship_info[Ships[objp->instance].ship_info_index];
		state.lockout_until = now + sip.alcubierre_buffer_lockout;
		alcubierre_buffer_log("Alcubierre buffer: end %s at %.3f s (%s), overloaded, buffer and warp locked out until %.3f s, demand peak %.2f, flow peak %.4f c\n",
			name, now, reason, state.lockout_until, state.demand_peak, state.flow_peak);
	} else {
		alcubierre_buffer_log("Alcubierre buffer: end %s at %.3f s (%s), demand peak %.2f, flow peak %.4f c\n", name, now, reason,
			state.demand_peak, state.flow_peak);
	}
}

void shipfx_alcubierre_buffer_release(object* objp, bool punish)
{
	if (auto* state = alcubierre_buffer_find(objp)) {
		alcubierre_buffer_end(*state, "released", punish);
	}
}

void shipfx_alcubierre_buffer_own_warp(object* objp)
{
	if (auto* state = alcubierre_buffer_find(objp)) {
		alcubierre_buffer_end(*state, "own warp");
	}
}

void shipfx_alcubierre_buffer_set_auto(object* objp, bool enable)
{
	if (objp && objp->type == OBJ_SHIP && alcubierre_buffer_enabled()) {
		auto& state = alcubierre_buffer_state_for(objp);
		state.auto_brace = enable;
		state.auto_explicit = true;
	}
}

bool shipfx_alcubierre_buffer_hud(const ship* shipp, AlcubierreBufferHud& out)
{
	const auto& sip = Ship_info[shipp->ship_info_index];
	if (!alcubierre_buffer_enabled() || !sip.alcubierre_buffer || sip.alcubierre_buffer_capacity <= 0.0f) {
		return false;
	}
	out = AlcubierreBufferHud{};
	out.capacity = sip.alcubierre_buffer_capacity;
	const double now = alcubierre_now();
	const auto* state = shipp->objnum >= 0 ? alcubierre_buffer_find(&Objects[shipp->objnum]) : nullptr;
	if (state) {
		out.demand = static_cast<float>(std::min(state->demand, 1.0e30));
		out.strength = static_cast<float>(state->strength);
	}
	if (state && state->braced) {
		out.state = AlcubierreBufferHudState::Braced;
	} else if (state && now < state->lockout_until) {
		out.state = AlcubierreBufferHudState::Lockout;
		out.time_left = static_cast<float>(state->lockout_until - now);
	} else if (state && now < state->cooldown_until) {
		out.state = AlcubierreBufferHudState::Cooldown;
		out.time_left = static_cast<float>(state->cooldown_until - now);
	} else if (!ship_engine_ok_to_warp_unbuffered(const_cast<ship*>(shipp)) || shipp->flags[Ship::Ship_Flags::Dying]) {
		out.state = AlcubierreBufferHudState::Offline;
	}
	return true;
}

// The buffer's shape for one defender and one transit over the field interval [t0, t1]: R_D = 1.35 hull radius, the
// centre path from the attacker's flow.
static alc::Buffer alcubierre_make_buffer(const AlcubierreTransit& transit, const object* target, double strength, double t0,
	double t1)
{
	alc::Buffer buffer;
	buffer.shape.kind = alc::ShapeKind::CompactPoly;
	buffer.shape.radius = ALCUBIERRE_BUFFER_RADIUS_FACTOR * alcubierre_buffer_hull_radius(target);
	buffer.strength = strength;
	const alc::Vec3 start = alcubierre_to_vec(target->last_pos) - alcubierre_to_vec(transit.drift) * (t0 - transit.ref_time);
	const alc::Vec3 centre_p = alc::momentum_from_velocity(
		alcubierre_to_vec(target->phys_info.vel) - alcubierre_to_vec(transit.drift), transit.field.c);
	alc::buffer_set_path(transit.field, buffer, t0, t1, start, centre_p);
	return buffer;
}

// A wall of a moving transit is predicted to reach the hull within the prediction window: the sampled analytic
// path of the bubble centre (alc::center) against the ship's straight-line path, both in the field frame. Returns the id of
// the transit whose wall it is, 0 when there is none.
static int alcubierre_buffer_wall_predicted(const object* objp)
{
	for (const auto& transit : Alcubierre_transits) {
		if (!transit->interacts()) {
			continue;
		}
		const auto& trajectory = transit->field.trajectory;
		const double reach = transit->field.shape.outer() + alcubierre_buffer_hull_radius(objp);
		const alc::Vec3 position = alcubierre_to_vec(objp->pos);
		const alc::Vec3 velocity = alcubierre_to_vec(objp->phys_info.vel);
		const alc::Vec3 drift = alcubierre_to_vec(transit->drift);
		alc::Vec3 previous;
		bool have_previous = false;
		for (double tau = 0.0; tau <= ALCUBIERRE_BUFFER_PREDICT_WINDOW + 1.0e-9; tau += ALCUBIERRE_BUFFER_PREDICT_STEP) {
			const double t = transit->clock + tau;
			const alc::Vec3 relative = (position + velocity * tau - drift * (t - transit->ref_time)) - alc::center(trajectory, t);
			if (have_previous) {
				const alc::Vec3 segment = relative - previous;
				const double length_squared = alc::dot(segment, segment);
				const double u = length_squared > 0.0 ? std::clamp(-alc::dot(previous, segment) / length_squared, 0.0, 1.0) : 0.0;
				if (alc::length(previous + segment * u) < reach && std::fabs(alc::speed(trajectory, t)) > ALCUBIERRE_BUFFER_PREDICT_MIN_SPEED) {
					return transit->id;
				}
			}
			previous = relative;
			have_previous = true;
		}
	}
	return 0;
}

enum class AlcubierreRefusal { None = 0, Cooldown = 1, WallOnHull = 2 };

static AlcubierreRefusal alcubierre_buffer_refusal(AlcubierreBufferState* state, const object* objp, double now)
{
	if (!state) {
		return AlcubierreRefusal::None;
	}
	if (now < state->cooldown_until) {
		return AlcubierreRefusal::Cooldown;
	}
	return alcubierre_buffer_wall_blocked(*state, objp) ? AlcubierreRefusal::WallOnHull : AlcubierreRefusal::None;
}

static void alcubierre_buffer_predict(double now)
{
	for (auto* so = GET_FIRST(&Ship_obj_list); so != END_OF_LIST(&Ship_obj_list); so = GET_NEXT(so)) {
		auto* objp = &Objects[so->objnum];
		const auto& sip = Ship_info[Ships[objp->instance].ship_info_index];
		if (!sip.alcubierre_buffer) {
			continue;
		}
		const auto* state = alcubierre_buffer_find(objp);
		const bool wants_auto = state && state->auto_explicit ? state->auto_brace : (objp != Player_obj || Alcubierre_player_auto_brace);
		if (!wants_auto || (state && (state->braced || now < state->lockout_until)) || !alcubierre_buffer_available(objp)) {
			continue;
		}
		const int wall = alcubierre_buffer_wall_predicted(objp);
		if (wall == 0) {
			continue;
		}
		// A refused brace is logged once for each wall and reason; the prediction runs again every 0.1 s.
		auto* mutable_state = alcubierre_buffer_find(objp);
		const AlcubierreRefusal refusal = alcubierre_buffer_refusal(mutable_state, objp, now);
		if (refusal == AlcubierreRefusal::None) {
			alcubierre_buffer_log("Alcubierre buffer: wall predicted over %s within %.1f s\n", Ships[objp->instance].ship_name,
				ALCUBIERRE_BUFFER_PREDICT_WINDOW);
			shipfx_alcubierre_buffer_brace(objp);
			continue;
		}
		const int key = 4 * wall + static_cast<int>(refusal);
		if (std::find(mutable_state->refusals_logged.begin(), mutable_state->refusals_logged.end(), key) == mutable_state->refusals_logged.end()) {
			mutable_state->refusals_logged.push_back(key);
			alcubierre_buffer_log("Alcubierre buffer: wall predicted over %s (transit %d), brace refused: %s\n", Ships[objp->instance].ship_name,
				wall, refusal == AlcubierreRefusal::Cooldown ? "cooldown" : "a wall of the last brace is still on the hull");
		}
	}
}

static void alcubierre_buffer_remove_history(AlcubierreBufferState& state, double now)
{
	size_t drop = 0;
	while (drop < state.history.size() && state.history[drop].time < now - ALCUBIERRE_BUFFER_HISTORY_SPAN) {
		++drop;
	}
	if (drop > 0) {
		state.history.erase(state.history.begin(), state.history.begin() + drop);
	}
}

// Lifecycle of the buffers, once per frame: duration, engines, the position history for the lens, and the
// prediction of the AI.
static void alcubierre_buffer_update()
{
	if (!alcubierre_buffer_enabled()) {
		return;
	}
	const double now = alcubierre_now();
	const bool has_active_transit = std::any_of(Alcubierre_transits.cbegin(), Alcubierre_transits.cend(),
		[](const auto& transit) { return transit->interacts(); });
	for (size_t i = 0; i < Alcubierre_buffers.size();) {
		auto& state = Alcubierre_buffers[i];
		auto* objp = state.object.objp_or_null();
		if (!alcubierre_buffer_state_current(state, objp) || objp->flags[Object::Object_Flags::Should_be_dead]) {
			Alcubierre_buffers.erase(Alcubierre_buffers.begin() + i);
			continue;
		}
		const auto& sip = Ship_info[Ships[objp->instance].ship_info_index];
		if (!has_active_transit) {
			state.demand = 0.0;
			state.strength = 1.0;
		}
		if (state.braced) {
			if (alcubierre_is_transit_member(objp)) {
				alcubierre_buffer_end(state, "own warp");
			} else if (Ships[objp->instance].flags[Ship::Ship_Flags::Dying]) {
				alcubierre_buffer_end(state, "destroyed");
			} else if (!ship_engine_ok_to_warp_unbuffered(&Ships[objp->instance])) {
				alcubierre_buffer_end(state, "engines");
			} else if (now - state.t_on >= sip.alcubierre_buffer_duration) {
				alcubierre_buffer_end(state, "duration");
			} else if (state.overloaded && state.demand <= 0.0) {
				alcubierre_buffer_end(state, "overload, wall passed");
			}
		}
		if (alcubierre_buffer_factor(state, now) > 0.0) {
			state.history.push_back({now, objp->pos});
		}
		alcubierre_buffer_remove_history(state, now);
		++i;
	}
	if (has_active_transit && now >= Alcubierre_next_prediction) {
		Alcubierre_next_prediction = now + ALCUBIERRE_BUFFER_PREDICT_PERIOD;
		alcubierre_buffer_predict(now);
	}
}

static bool alcubierre_sample_is_after(double time, const AlcubierreBufferSample& sample)
{
	return time < sample.time;
}

static vec3d alcubierre_buffer_position_at(const AlcubierreBufferState& state, double time)
{
	const auto& history = state.history;
	if (time <= history.front().time) {
		return history.front().position;
	}
	if (time >= history.back().time) {
		return history.back().position;
	}
	// The last sample that is not after `time`; the history spans the whole trace window, so a linear scan per read would
	// cost the dense reads of every frame the length of it.
	const auto after = std::upper_bound(history.begin(), history.end(), time, alcubierre_sample_is_after);
	const size_t i = std::min(static_cast<size_t>(after - history.begin()) - 1, history.size() - 2);
	const double span = history[i + 1].time - history[i].time;
	const float w = span > 0.0 ? static_cast<float>((time - history[i].time) / span) : 0.0f;
	const vec3d& a = history[i].position;
	const vec3d& b = history[i + 1].position;
	vec3d out;
	out.xyz.x = a.xyz.x + (b.xyz.x - a.xyz.x) * w;
	out.xyz.y = a.xyz.y + (b.xyz.y - a.xyz.y) * w;
	out.xyz.z = a.xyz.z + (b.xyz.z - a.xyz.z) * w;
	return out;
}

// The place of the defender `age` seconds ago in the field frame of the transit (the lab place minus the drift of the field).
static alc::Vec3 alcubierre_buffer_field_place(const AlcubierreBufferState& state, const AlcubierreTransit& transit, double now, double age)
{
	const alc::Vec3 lab = alcubierre_to_vec(alcubierre_buffer_position_at(state, now - age));
	return lab - alcubierre_to_vec(transit.drift) * ((transit.clock - age) - transit.ref_time);
}

// The buffer of the braced defender whose bubble meets the swept bubble of this transit, for the lens: the pair
// is carried in the attacker's bubble slot (MODEL.md section 13).
static void alcubierre_buffer_fill_view(const AlcubierreTransit& transit, AlcubierreBubbleView& view)
{
	if (Alcubierre_buffers.empty() || !alcubierre_buffer_enabled()) {
		return;
	}
	const double now = alcubierre_now();
	const auto& trajectory = transit.field.trajectory;
	const alc::Vec3 drift = alcubierre_to_vec(transit.drift);
	for (const auto& state : Alcubierre_buffers) {
		auto* objp = state.object.objp_or_null();
		if (!alcubierre_buffer_state_current(state, objp) || state.history.empty() ||
		    (!state.braced && now - state.t_off > ALCUBIERRE_BUFFER_HISTORY_SPAN) ||
			alcubierre_is_transit_member(objp)) {
			continue;
		}
		alc::Shape shape_d;
		shape_d.radius = ALCUBIERRE_BUFFER_RADIUS_FACTOR * alcubierre_buffer_hull_radius(objp);
		const alc::Vec3 centre_now = alcubierre_to_vec(objp->pos) - drift * (transit.clock - transit.ref_time);
		const alc::Vec3 a0 = alc::center(trajectory, transit.clock);
		const alc::Vec3 segment = alc::center(trajectory, transit.clock - alc::kHistoryWindow) - a0;
		const double length_squared = alc::dot(segment, segment);
		const double u = length_squared > 0.0 ? std::clamp(alc::dot(centre_now - a0, segment) / length_squared, 0.0, 1.0) : 0.0;
		if (alc::length(centre_now - (a0 + segment * u)) >= transit.field.shape.outer() + shape_d.outer() + 1.0) {
			continue;
		}
		view.buffer_radius = static_cast<float>(shape_d.radius);
		view.buffer_hull = alcubierre_buffer_hull_radius(objp);
		view.buffer_strength = static_cast<float>(state.strength);
		view.buffer_on = static_cast<float>(transit.clock - (now - state.t_on));
		view.buffer_off = state.braced ? 1.0e9f : static_cast<float>(transit.clock - (now - state.t_off));
		// The samples of the history are placed where the matched flow changes (MODEL.md section 13.4): the flow is read
		// densely first, and the sixteen ages follow its variation.
		double dense_flow[ALCUBIERRE_BUFFER_DENSE_SAMPLES];
		for (int j = 0; j < ALCUBIERRE_BUFFER_DENSE_SAMPLES; ++j) {
			const double age = j * ALCUBIERRE_BUFFER_DENSE_STEP;
			dense_flow[j] = alc::buffer_matched_flow(transit.field, shape_d, alcubierre_buffer_field_place(state, transit, now, age), transit.clock - age);
		}
		double ages[ALCUBIERRE_BUFFER_HISTORY];
		alc::buffer_history_ages(dense_flow, ALCUBIERRE_BUFFER_DENSE_SAMPLES, ALCUBIERRE_BUFFER_DENSE_STEP, ALCUBIERRE_BUFFER_HISTORY, ALCUBIERRE_BUFFER_FINE, ages);
		float nearest_depth = 1.0e30f;
		double flow_peak = 0.0;
		double distance_now = 1.0e30;
		for (int k = 0; k < ALCUBIERRE_BUFFER_HISTORY; ++k) {
			const double age = ages[k];
			view.buffer_age[k] = static_cast<float>(age);
			const alc::Vec3 place = alcubierre_buffer_field_place(state, transit, now, age);
			const alc::Vec3 field_relative = place - trajectory.anchor;
			const vec3d world = alcubierre_to_vec3d(field_relative);
			vm_vec_rotate(&view.buffer_centre[k], &world, &Eye_matrix);
			vec3d at_anchor;
			vm_vec_add(&at_anchor, &view.buffer_centre[k], &view.anchor);
			nearest_depth = std::min(nearest_depth, at_anchor.xyz.z);
			if (k == 0) {
				distance_now = vm_vec_mag(&at_anchor);
			}
			const double flow = alc::buffer_matched_flow(transit.field, shape_d, place, transit.clock - age);
			view.buffer_flow[k] = static_cast<float>(flow);
			flow_peak = std::max(flow_peak, std::fabs(flow));
		}
		// The straight c[0]-c[15] capsule of the lens test is widened by how far the sampled path leaves that line.
		const alc::Vec3 path_a = alcubierre_to_vec(view.buffer_centre[0]);
		const alc::Vec3 path_b = alcubierre_to_vec(view.buffer_centre[ALCUBIERRE_BUFFER_HISTORY - 1]);
		const alc::Vec3 path_segment = path_b - path_a;
		const double path_length_squared = alc::dot(path_segment, path_segment);
		double deviation = 0.0;
		for (int k = 0; k < ALCUBIERRE_BUFFER_HISTORY; ++k) {
			const alc::Vec3 sample = alcubierre_to_vec(view.buffer_centre[k]);
			const double along = path_length_squared > 0.0 ? std::clamp(alc::dot(sample - path_a, path_segment) / path_length_squared, 0.0, 1.0) : 0.0;
			deviation = std::max(deviation, alc::length(sample - (path_a + path_segment * along)));
		}
		view.buffer_margin = static_cast<float>(deviation);
		// With a matched flow whose light-travel image shift across the interior is under half a pixel, only the rays that meet
		// the attacker's wall as well as the defender's ball need the composite.
		const double pixel = g3_get_hfov(Proj_fov) / std::max(1, gr_screen.max_w);
		const double image_shift = flow_peak / transit.field.c * 2.0 * shape_d.inner() / std::max(distance_now, shape_d.radius);
		view.buffer_flow_small = image_shift < 0.5 * pixel;
		const float nearest_plane = Min_draw_distance + 1.0f;
		view.depth_plane = std::max(nearest_plane, std::min(view.depth_plane, nearest_depth - static_cast<float>(shape_d.outer())));
		return;
	}
}

struct AlcubierreDropout {
	int transit_id;
	double time;
};

// Use the strength and aggregate load at the subframe contact, not the possibly
// empty load at the far endpoint after a fast bubble has passed the defender.
static double alcubierre_buffer_contact_strength(const AlcubierreBufferState& state, const object* objp,
	const alc::Shape& shape, double capacity, double now, double frametime, double frame_offset)
{
	const double ramp = alcubierre_buffer_factor(state, now - frametime + frame_offset);
	if (ramp <= ALCUBIERRE_BUFFER_DROPOUT_STRENGTH) {
		return 0.0;
	}
	const auto start = alcubierre_to_vec(objp->last_pos);
	const auto lab = start + (alcubierre_to_vec(objp->pos) - start) * (frame_offset / frametime);
	double demand = 0.0;
	for (const auto& transit : Alcubierre_transits) {
		if (!transit->interacts() || transit->clock <= transit->previous_clock) {
			continue;
		}
		const double t = transit->previous_clock + frame_offset;
		if (t > transit->clock + 1.0e-9) {
			continue;
		}
		alc::Buffer instant;
		instant.shape = shape;
		instant.t_begin = instant.t_end = t;
		instant.path[0] = lab - alcubierre_to_vec(transit->drift) * (t - transit->ref_time);
		if (alc::length(instant.path[0] - alc::center(transit->field.trajectory, t)) >= shape.outer() + transit->field.shape.outer()) {
			continue;
		}
		instant.flow[0] = alc::buffer_matched_flow(transit->field, shape, instant.path[0], t);
		demand += alc::buffer_demand(transit->field, instant, t);
		if (!std::isfinite(demand) || ramp * alc::buffer_strength_for(demand, capacity) <= ALCUBIERRE_BUFFER_DROPOUT_STRENGTH) {
			return 0.0;
		}
	}
	return ramp * alc::buffer_strength_for(demand, capacity);
}

static void alcubierre_buffer_collect_dropouts(const AlcubierreBufferState& state, const object* objp, double now,
	double frametime, double capacity, SCP_vector<AlcubierreDropout>& dropouts)
{
	alc::Shape shape;
	shape.radius = ALCUBIERRE_BUFFER_RADIUS_FACTOR * alcubierre_buffer_hull_radius(objp);
	const auto start = alcubierre_to_vec(objp->last_pos);
	const auto delta = alcubierre_to_vec(objp->pos) - start;
	for (const auto& transit : Alcubierre_transits) {
		const double t0 = transit->previous_clock;
		const double t1 = transit->clock;
		if (!transit->interacts() || t1 <= t0) {
			continue;
		}
		const auto drift = alcubierre_to_vec(transit->drift);
		const auto x0 = start - drift * (t0 - transit->ref_time);
		// Every object post-step advances the same shared frame if called.
		// A transit started too late to get a post-step has t0==t1 above.
		// If this leg ends early, use only the matching fraction of the
		// defender's motion instead of its endpoint at the full frame time.
		const auto x1 = start + delta * std::min((t1 - t0) / frametime, 1.0) - drift * (t1 - transit->ref_time);
		const double hit = alc::buffer_intercept_time(transit->field.trajectory, x0, x1, t0, t1, shape.inner(),
			[&](double t) {
				return alcubierre_buffer_contact_strength(state, objp, shape, capacity, now, frametime,
					std::min(t - t0, frametime)) > ALCUBIERRE_BUFFER_DROPOUT_STRENGTH;
			});
		if (hit < 0.0) {
			continue;
		}
		auto prior = std::find_if(dropouts.begin(), dropouts.end(),
			[&](const auto& dropout) { return dropout.transit_id == transit->id; });
		if (prior == dropouts.end()) {
			dropouts.push_back({transit->id, hit});
		} else {
			prior->time = std::min(prior->time, hit);
		}
	}
}

// Make a predicted buffer interruption the end of the proposed hull sweep, but
// do not play the cue or release the assembly until closer hull hits are known.
static void alcubierre_buffer_clip_transits(const SCP_vector<AlcubierreDropout>& dropouts)
{
	for (const auto& dropout : dropouts) {
		auto* transit = alcubierre_find(dropout.transit_id);
		if (!transit || !transit->interacts() || transit->members.empty()) {
			continue;
		}
		const auto* attacker = transit->members.front().objp_or_null();
		if (!attacker || attacker->type != OBJ_SHIP || attacker->flags[Object::Object_Flags::Should_be_dead]) {
			continue;
		}
		auto& ship = Ships[attacker->instance];
		auto* effect = transit->arriving ? ship.warpin_effect.get() : ship.warpout_effect.get();
		if (effect && effect->isAlcubierre() && static_cast<WE_Alcubierre*>(effect)->transitId() == dropout.transit_id) {
			static_cast<WE_Alcubierre*>(effect)->setInterceptPose(*transit, dropout.time);
			transit->buffer_contact_pending = true;
		}
	}
}

// Demand and strength of every braced defender for the transit intervals of this frame (MODEL.md section 13).
static void alcubierre_buffer_prepare(float frametime, SCP_vector<AlcubierreDropout>& dropouts)
{
	if (Alcubierre_buffers.empty() || !alcubierre_buffer_enabled()) {
		return;
	}
	const double now = alcubierre_now();
	for (auto& state : Alcubierre_buffers) {
		auto* objp = state.object.objp_or_null();
		if (!alcubierre_buffer_state_current(state, objp) || objp->flags[Object::Object_Flags::Should_be_dead] ||
		    (alcubierre_buffer_factor(state, now) <= 0.0 && alcubierre_buffer_factor(state, now - frametime) <= 0.0) ||
		    alcubierre_is_transit_member(objp)) {
			continue;
		}
		auto* shipp = &Ships[objp->instance];
		const auto& sip = Ship_info[shipp->ship_info_index];
		const double capacity = sip.alcubierre_buffer_capacity;
		if (!sip.alcubierre_buffer || !std::isfinite(capacity) || capacity <= 0.0) {
			continue;
		}
		double total = 0.0;
		for (const auto& transit : Alcubierre_transits) {
			if (!transit->interacts()) {
				continue;
			}
			const double t0 = transit->previous_clock;
			const double t1 = transit->clock;
			alc::Shape shape;
			shape.radius = ALCUBIERRE_BUFFER_RADIUS_FACTOR * alcubierre_buffer_hull_radius(objp);
			const double extent = shape.outer();
			if (t1 <= t0 || !alcubierre_reaches_path(*transit, objp->last_pos, alcubierre_target_prefix_end(objp, t1 - t0, frametime), t0, t1, extent)) {
				continue;
			}
			const alc::Buffer buffer = alcubierre_make_buffer(*transit, objp, 1.0, t0, t1);
			for (const double flow : buffer.flow) {
				state.flow_peak = std::max(state.flow_peak, std::fabs(flow) / transit->field.c);
			}
			total += alc::buffer_demand(transit->field, buffer, t1);
		}
		if (!std::isfinite(total)) {
			if (!state.nonfinite_logged) {
				state.nonfinite_logged = true;
				alcubierre_buffer_log("Alcubierre buffer: non-finite demand on %s at %.3f s, treated as an overload\n", shipp->ship_name, now);
			}
			total = ALCUBIERRE_BUFFER_NONFINITE_DEMAND;
		}
		state.demand = total;
		state.demand_peak = std::max(state.demand_peak, total);
		state.strength = alc::buffer_strength_for(total, capacity);
		alcubierre_buffer_collect_dropouts(state, objp, now, frametime, capacity, dropouts);
		if (total <= 0.0 || !state.braced) {
			continue;
		}
		const double load = std::min(total / capacity, 2.0);
		const float drain = static_cast<float>(sip.alcubierre_buffer_energy_drain * load * frametime * 0.5);
		shipp->weapon_energy = std::max(0.0f, shipp->weapon_energy - drain);
		shipp->afterburner_fuel = std::max(0.0f, shipp->afterburner_fuel - drain);
		if (total > capacity) {
			if (!state.overloaded) {
				alcubierre_buffer_log("Alcubierre buffer: OVERLOAD %s at %.3f s, demand %.2f against capacity %.2f, s %.3f\n", shipp->ship_name,
					now, total, capacity, state.strength);
			}
			// Overload weakens the buffer and drives its existing release/lockout
			// path. A passing warp must not destroy the defender's engines.
			state.overloaded = true;
		}
	}
}

struct AlcubierreDamage {
	object_h target;
	object_h source;
	std::uint64_t subsystem_generation = 0;
	int transit_id = 0;
	double strain = 0.0;
	float amount = 0.0f;
	bool lethal = false;   // the whole hull has taken the ultimate strain: the target is to be killed
};

static std::uint64_t alcubierre_crossing_generation(const object* target)
{
	return target->type == OBJ_SHIP ? ship_subsystem_generation(&Ships[target->instance]) : 0;
}

static AlcubierreCrossing* alcubierre_crossing_find(AlcubierreTransit& transit, const object* target)
{
	const auto generation = alcubierre_crossing_generation(target);
	for (auto& crossing : transit.crossings) {
		if (crossing.signature == target->signature && crossing.subsystem_generation == generation) {
			return &crossing;
		}
	}
	return nullptr;
}

static AlcubierreCrossing& alcubierre_crossing_for(AlcubierreTransit& transit, const object* target)
{
	if (auto* found = alcubierre_crossing_find(transit, target)) {
		return *found;
	}
	transit.crossings.emplace_back();
	transit.crossings.back().signature = target->signature;
	// A replacement class owns new geometry. Retain damage already applied to
	// the live ship, but don't transfer strain, pending work or old max hull.
	transit.crossings.back().subsystem_generation = alcubierre_crossing_generation(target);
	return transit.crossings.back();
}

// The cells of a hull for the tide (MODEL.md section 8): a grid over the model's bounding box with at most
// ALCUBIERRE_TIDE_CELLS_PER_AXIS cells along an axis and a cell edge of at least four times the cloud extent of the wall
// (0.12 R_wall). Only the cells whose centre is inside the bounding ellipsoid of the hull are kept. A hull whose axes are all
// shorter than that edge (a fighter in any ordinary wall) is one cell: the whole bounding box. An object without a model is one
// ball of its radius. Each cell has the same volume, so the weights are equal and add to 1.
static void alcubierre_build_tide_cells(const object* target, double wall_radius, SCP_vector<AlcubierreTideCell>& cells)
{
	cells.clear();
	alc::Vec3 centre;
	alc::Vec3 half;
	int count[3] = {1, 1, 1};
	bool boxed = false;
	if (target->type == OBJ_SHIP) {
		const auto* pm = model_get(Ship_info[Ships[target->instance].ship_info_index].model_num);
		if (pm) {
			centre = {0.5 * (pm->mins.xyz.x + pm->maxs.xyz.x), 0.5 * (pm->mins.xyz.y + pm->maxs.xyz.y), 0.5 * (pm->mins.xyz.z + pm->maxs.xyz.z)};
			half = {0.5 * (pm->maxs.xyz.x - pm->mins.xyz.x), 0.5 * (pm->maxs.xyz.y - pm->mins.xyz.y), 0.5 * (pm->maxs.xyz.z - pm->mins.xyz.z)};
			boxed = half.x + half.y + half.z > 0.0;
			const double edge = 4.0 * 0.12 * wall_radius;
			for (int i = 0; i < 3; ++i) {
				count[i] = std::clamp(static_cast<int>(std::floor(2.0 * alc::component(half, i) / std::max(edge, 1.0e-6))), 1,
					ALCUBIERRE_TIDE_CELLS_PER_AXIS);
			}
		}
	}
	const int most = std::max({count[0], count[1], count[2]});
	AlcubierreTideCell proto;
	proto.extent = std::min(0.5 * target->radius / most, 0.12 * wall_radius);
	proto.weight = 1.0;
	if (!boxed) {
		proto.ball = true;
		proto.half = {target->radius, target->radius, target->radius};
		cells.push_back(proto);
		return;
	}
	proto.offset = centre;
	proto.half = {half.x / count[0], half.y / count[1], half.z / count[2]};
	if (most == 1) {
		cells.push_back(proto);
		return;
	}
	for (int ix = 0; ix < count[0]; ++ix) {
		for (int iy = 0; iy < count[1]; ++iy) {
			for (int iz = 0; iz < count[2]; ++iz) {
				const double n[3] = {2.0 * ((ix + 0.5) / count[0] - 0.5), 2.0 * ((iy + 0.5) / count[1] - 0.5), 2.0 * ((iz + 0.5) / count[2] - 0.5)};
				if (n[0] * n[0] + n[1] * n[1] + n[2] * n[2] > 1.0) {
					continue;
				}
				AlcubierreTideCell cell = proto;
				cell.offset = {centre.x + n[0] * half.x, centre.y + n[1] * half.y, centre.z + n[2] * half.z};
				cells.push_back(cell);
			}
		}
	}
	if (cells.empty()) {
		proto.half = half;
		cells.push_back(proto);
		return;
	}
	for (auto& cell : cells) {
		cell.weight = 1.0 / static_cast<double>(cells.size());
	}
}

// The distance from the object's position to the farthest part of its cells: the sphere the prefilter of the tide uses. For a ship it
// is the bounding box (a cell is a box of it), and not only the model radius.
static double alcubierre_tide_extent(const object* target)
{
	double extent = target->radius;
	if (target->type == OBJ_SHIP) {
		const auto* pm = model_get(Ship_info[Ships[target->instance].ship_info_index].model_num);
		if (pm) {
			const double x = std::max(std::fabs(pm->mins.xyz.x), std::fabs(pm->maxs.xyz.x));
			const double y = std::max(std::fabs(pm->mins.xyz.y), std::fabs(pm->maxs.xyz.y));
			const double z = std::max(std::fabs(pm->mins.xyz.z), std::fabs(pm->maxs.xyz.z));
			extent = std::max(extent, std::sqrt(x * x + y * y + z * z));
		}
	}
	return extent;
}

// The radius about the object's position inside which a wall can matter to it: the cells, and with the buffer up the ball D.
static double alcubierre_tide_prefilter(const object* target)
{
	double extent = alcubierre_tide_extent(target);
	const AlcubierreBufferState* state = alcubierre_buffer_find(target);
	if (state && alcubierre_buffer_factor(*state, alcubierre_now()) > 0.0) {
		extent = std::max(extent, ALCUBIERRE_BUFFER_RADIUS_FACTOR * static_cast<double>(alcubierre_buffer_hull_radius(target)));
	}
	return extent;
}

static alc::Vec3 alcubierre_to_local(const object* target, const alc::Vec3& world)
{
	const vec3d source = alcubierre_to_vec3d(world);
	vec3d local;
	vm_vec_rotate(&local, &source, &target->orient);
	return alcubierre_to_vec(local);
}

static alc::Vec3 alcubierre_to_world(const object* target, const alc::Vec3& local)
{
	const vec3d source = alcubierre_to_vec3d(local);
	vec3d world;
	vm_vec_unrotate(&world, &source, &target->orient);
	return alcubierre_to_vec(world);
}

// The point of the cell nearest to `point` (object axes).
static alc::Vec3 alcubierre_cell_nearest(const AlcubierreTideCell& cell, const alc::Vec3& point)
{
	if (cell.ball) {
		const alc::Vec3 offset = point - cell.offset;
		const double distance = alc::length(offset);
		return distance <= cell.half.x ? point : cell.offset + offset * (cell.half.x / distance);
	}
	return {std::clamp(point.x, cell.offset.x - cell.half.x, cell.offset.x + cell.half.x),
		std::clamp(point.y, cell.offset.y - cell.half.y, cell.offset.y + cell.half.y),
		std::clamp(point.z, cell.offset.z - cell.half.z, cell.offset.z + cell.half.z)};
}

// The point of the cell farthest from `point` (object axes).
static alc::Vec3 alcubierre_cell_farthest(const AlcubierreTideCell& cell, const alc::Vec3& point)
{
	if (cell.ball) {
		const alc::Vec3 offset = point - cell.offset;
		const double distance = alc::length(offset);
		const alc::Vec3 direction = distance > 1.0e-12 ? offset / distance : alc::Vec3{1.0, 0.0, 0.0};
		return cell.offset - direction * cell.half.x;
	}
	return {cell.offset.x + (point.x <= cell.offset.x ? cell.half.x : -cell.half.x),
		cell.offset.y + (point.y <= cell.offset.y ? cell.half.y : -cell.half.y),
		cell.offset.z + (point.z <= cell.offset.z ? cell.half.z : -cell.half.z)};
}

// Where the cloud of a cell sits for the whole crossing: the point of the cell nearest to the middle of the wall (the radius
// (r_in + r_out) / 2 about the bubble centre `bubble`, object axes), on the segment from the point of the cell nearest to the
// centre to the point farthest from it (the distance grows along it), and kept one cloud extent inside the box. The cloud of a ball
// (an object without a model) stays at its centre.
static alc::Vec3 alcubierre_cell_anchor(const AlcubierreTideCell& cell, const alc::Vec3& bubble, double wall_middle)
{
	if (cell.ball) {
		return cell.offset;
	}
	const alc::Vec3 closest = alcubierre_cell_nearest(cell, bubble);
	alc::Vec3 pick = closest;
	if (alc::length(bubble - closest) < wall_middle) {
		const alc::Vec3 farthest = alcubierre_cell_farthest(cell, bubble);
		if (alc::length(bubble - farthest) <= wall_middle) {
			pick = farthest;
		} else {
			double lo = 0.0;
			double hi = 1.0;
			for (int i = 0; i < 40; ++i) {
				const double mid = 0.5 * (lo + hi);
				if (alc::length(bubble - (closest + (farthest - closest) * mid)) < wall_middle) {
					lo = mid;
				} else {
					hi = mid;
				}
			}
			pick = closest + (farthest - closest) * (0.5 * (lo + hi));
		}
	}
	const alc::Vec3 inner = {std::max(cell.half.x - cell.extent, 0.0), std::max(cell.half.y - cell.extent, 0.0),
		std::max(cell.half.z - cell.extent, 0.0)};
	return {std::clamp(pick.x, cell.offset.x - inner.x, cell.offset.x + inner.x), std::clamp(pick.y, cell.offset.y - inner.y, cell.offset.y + inner.y),
		std::clamp(pick.z, cell.offset.z - inner.z, cell.offset.z + inner.z)};
}

static double alcubierre_cell_distance(const AlcubierreTideCell& cell, const alc::Vec3& from, const alc::Vec3& to, double u)
{
	const alc::Vec3 bubble = from + (to - from) * u;
	return alc::length(bubble - alcubierre_cell_nearest(cell, bubble));
}

// The place on the path from `from` to `to` (as the fraction u of it) where the bubble centre first comes within `radius` of the
// cell, given the fraction `u_closest` at which it is nearest. The distance to a convex cell is convex along a line, so it falls
// to its minimum and the first place is found by bisection on [0, u_closest]. A path that starts inside gives 0, and one that does
// not come within `radius` gives the closest place.
static double alcubierre_cell_first_contact(const AlcubierreTideCell& cell, const alc::Vec3& from, const alc::Vec3& to, double u_closest,
	double radius)
{
	if (alcubierre_cell_distance(cell, from, to, 0.0) <= radius) {
		return 0.0;
	}
	if (alcubierre_cell_distance(cell, from, to, u_closest) >= radius) {
		return u_closest;
	}
	double lo = 0.0;
	double hi = u_closest;
	for (int i = 0; i < 40; ++i) {
		const double mid = 0.5 * (lo + hi);
		if (alcubierre_cell_distance(cell, from, to, mid) > radius) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	return hi;
}

// Does the wall of the transit reach the cell during [t0, t1]: the bubble centre, on the straight path between its places at t0 and
// t1 relative to the cell's box (object axes), comes within the outer radius of the box. The first time it does the anchor of
// the cell is chosen, and it is kept for the crossing: it is taken where the bubble centre first comes within the outer radius
// along that path, which does not depend on how long the frame is (the closest place of a frame does).
static bool alcubierre_cell_reach(const AlcubierreTransit& transit, const object* target, const vec3d& target_end,
	AlcubierreTideCell& cell, double t0, double t1)
{
	const alc::Vec3 drift = alcubierre_to_vec(transit.drift);
	const alc::Vec3 x0 = alcubierre_to_vec(target->last_pos) - drift * (t0 - transit.ref_time);
	const alc::Vec3 x1 = alcubierre_to_vec(target_end) - drift * (t1 - transit.ref_time);
	const alc::Vec3 from = alcubierre_to_local(target, alc::center(transit.field.trajectory, t0) - x0);
	const alc::Vec3 to = alcubierre_to_local(target, alc::center(transit.field.trajectory, t1) - x1);
	const double reach = transit.field.shape.outer() + 1.0;
	if (cell.ball) {
		if (const auto reached = alc::tide_sphere_reaches(from, to, cell.offset, cell.half.x, reach)) {
			if (*reached && !cell.anchored) {
				// Ball anchors are their centers, independent of first-contact time.
				cell.anchor = cell.offset;
				cell.anchored = true;
			}
			return *reached;
		}
	}
	double lo = 0.0;
	double hi = 1.0;
	for (int i = 0; i < 24; ++i) {
		const double first = lo + (hi - lo) / 3.0;
		const double second = hi - (hi - lo) / 3.0;
		if (alcubierre_cell_distance(cell, from, to, first) < alcubierre_cell_distance(cell, from, to, second)) {
			hi = second;
		} else {
			lo = first;
		}
	}
	const double u = 0.5 * (lo + hi);
	if (alcubierre_cell_distance(cell, from, to, u) >= reach) {
		return false;
	}
	if (!cell.anchored) {
		const double u_first = alcubierre_cell_first_contact(cell, from, to, u, transit.field.shape.outer());
		cell.anchor = alcubierre_cell_anchor(cell, from + (to - from) * u_first, 0.5 * (transit.field.shape.inner() + transit.field.shape.outer()));
		cell.anchored = true;
	}
	return true;
}

struct AlcubierreAssemblyMotion {
	SCP_vector<const object*> members;
	alc::Vec3 displacement;
	alc::Vec3 velocity_change;
	double mass = 0.0;
};

static double alcubierre_member_mass(const object* member)
{
	return std::isfinite(member->phys_info.mass) && member->phys_info.mass > 0.0f ? member->phys_info.mass : 1.0;
}

// Compute per-hull tide and damage before modifying any member's path.
// A braced carrier moves the group as one; otherwise average the members'
// predicted translations by mass, including stationary members in the total.
static void alcubierre_accumulate_assembly(SCP_vector<AlcubierreAssemblyMotion>& assemblies, const object* member,
	const alc::Vec3& delta, const alc::Vec3& dv, bool braced)
{
	auto found = std::find_if(assemblies.begin(), assemblies.end(), [member](const auto& group) {
		return std::find(group.members.begin(), group.members.end(), member) != group.members.end();
	});
	if (found == assemblies.end()) {
		assemblies.emplace_back();
		found = std::prev(assemblies.end());
		alcubierre_collect_assembly(member, found->members);
		for (const auto* partner : found->members) {
			if (!partner->flags[Object::Object_Flags::Should_be_dead]) {
				found->mass += alcubierre_member_mass(partner);
			}
		}
	}
	const double weight = braced || found->mass <= 0.0 ? 1.0 : alcubierre_member_mass(member) / found->mass;
	found->displacement += delta * weight;
	found->velocity_change += dv * weight;
}

static void alcubierre_apply_assembly_motion(const SCP_vector<AlcubierreAssemblyMotion>& assemblies)
{
	for (const auto& group : assemblies) {
		const vec3d delta = alcubierre_to_vec3d(group.displacement);
		for (const auto* member : group.members) {
			if (member->flags[Object::Object_Flags::Should_be_dead]) {
				continue;
			}
			auto* partner = const_cast<object*>(member);
			partner->pos += delta;
			partner->last_pos += delta;
			alcubierre_add_velocity(partner, group.velocity_change);
		}
	}
}

// The wall reached the cell during [t0, t1]: that time awaits integration of the cell's cloud.
static void alcubierre_cell_note_reach(AlcubierreTideCell& cell, double t0, double t1)
{
	const double length = t1 - t0;
	cell.reach_time += length;
	if (cell.pending_time > 0.0) {
		cell.gap_time += std::max(0.0, t0 - cell.pending_to);
	} else {
		cell.pending_from = t0;
	}
	cell.pending_to = t1;
	cell.pending_time += length;
}

// The interval a cell with time pending is integrated over: from the start of the pending span to its end, but no more than
// ALCUBIERRE_TIDE_CATCHUP_MAX seconds back from the end (what is older is counted in dropped_time and not integrated).
static void alcubierre_cell_take_pending(AlcubierreTideCell& cell, double& from, double& to)
{
	to = cell.pending_to;
	const double span = cell.pending_to - cell.pending_from;
	from = span > ALCUBIERRE_TIDE_CATCHUP_MAX ? to - ALCUBIERRE_TIDE_CATCHUP_MAX : cell.pending_from;
	cell.dropped_time += span - (to - from);
	Alcubierre_catchup_dropped += span - (to - from);
	cell.pending_time = 0.0;
	cell.pending_from = 0.0;
	cell.pending_to = 0.0;
}

static double alcubierre_cell_pending_span(const AlcubierreTideCell& cell)
{
	return cell.pending_time > 0.0 ? cell.pending_to - cell.pending_from : 0.0;
}

// Budget units for integrating `span` seconds of a cell (capped as alcubierre_cell_take_pending caps it) in a frame of
// length `frame_dt`: one unit per frame interval, at least one.
static int alcubierre_cell_budget_units(double span, double frame_dt)
{
	const double capped = std::min(span, ALCUBIERRE_TIDE_CATCHUP_MAX);
	if (!(frame_dt > 0.0) || !(capped > frame_dt)) {
		return 1;
	}
	return std::min(static_cast<int>(std::ceil(capped / frame_dt - 1e-9)), ALCUBIERRE_TIDE_CELLS_PER_FRAME);
}

// Does this crossing still owe a cell some integration (the budget skipped it)?
static bool alcubierre_crossing_owes(const AlcubierreCrossing& crossing)
{
	for (const auto& cell : crossing.cells) {
		if (cell.pending_time > 0.0) {
			return true;
		}
	}
	return false;
}

static bool alcubierre_target_owed(AlcubierreTransit& transit, const object* target)
{
	const AlcubierreCrossing* crossing = alcubierre_crossing_find(transit, target);
	return crossing != nullptr && alcubierre_crossing_owes(*crossing);
}

// One object crossing one field over the field interval [t0, t1] of this frame (MODEL.md section 8). Each cell of the hull whose
// box the wall reaches carries its own cloud; the hull is charged the volume-weighted sum of the cells' damage increments, and its
// centre, velocity and rotation get the volume-weighted mean of the cells' changes (a cell the wall does not reach changes
// nothing). With the buffer up the centre moves as the composite field carries the hull centre, and a docked assembly moves with it.
static void alcubierre_apply_tide(AlcubierreTransit& transit, object* target, object* source, const vec3d& target_end, double t0, double t1,
	SCP_vector<AlcubierreDamage>& damage, SCP_vector<AlcubierreAssemblyMotion>& assemblies)
{
	if (t1 <= t0) {
		return;
	}
	const alc::Field& field = transit.field;
	const double c = field.c;
	AlcubierreCrossing* crossing = alcubierre_crossing_find(transit, target);
	SCP_vector<AlcubierreTideCell> layout;
	if (!crossing) {
		alcubierre_build_tide_cells(target, field.shape.radius, layout);
	}
	SCP_vector<AlcubierreTideCell>* cells = crossing ? &crossing->cells : &layout;
	if (cells->empty() || cells->front().extent <= 0.0) {
		return;
	}

	alc::Buffer buffer;
	const alc::Buffer* buffer_in_use = nullptr;
	const AlcubierreBufferState* buffer_state = alcubierre_buffer_find(target);
	if (buffer_state) {
		const double applied = buffer_state->strength * alcubierre_buffer_factor(*buffer_state, alcubierre_now());
		if (applied > 0.0) {
			buffer = alcubierre_make_buffer(transit, target, applied, t0, t1);
			buffer_in_use = &buffer;
		}
	}

	const size_t cell_count = cells->size();
	SCP_vector<char> reached(cell_count, 0);
	int reached_count = 0;
	bool owed = false;
	for (size_t i = 0; i < cell_count; ++i) {
		reached[i] = alcubierre_cell_reach(transit, target, target_end, (*cells)[i], t0, t1);
		reached_count += reached[i] ? 1 : 0;
		owed = owed || (*cells)[i].pending_time > 0.0;
	}
	const bool ball_met = buffer_in_use && alcubierre_reaches_path(transit, target->last_pos, target_end, t0, t1, buffer.shape.radius);
	if (reached_count == 0 && !ball_met && !owed) {
		return;
	}
	if (!crossing) {
		crossing = &alcubierre_crossing_for(transit, target);
		crossing->cells = std::move(layout);
		crossing->hull_reference = alcubierre_hull_maximum(target);
		cells = &crossing->cells;
	}

	const alc::Vec3 axes[3] = {alcubierre_to_vec(target->orient.vec.rvec), alcubierre_to_vec(target->orient.vec.uvec),
		alcubierre_to_vec(target->orient.vec.fvec)};
	const alc::Vec3 drift_shift = alcubierre_to_vec(transit.drift) * (t0 - transit.ref_time);
	// The game velocity is the object's velocity relative to the Eulerian flow, so that a free object
	// outside the field keeps p and is displaced by b alone while the wall overlaps it.
	const alc::Vec3 centre_p = alc::momentum_from_velocity(
		alcubierre_to_vec(target->phys_info.vel) - alcubierre_to_vec(transit.drift), c);

	if (!crossing->begun) {
		crossing->begun = true;
		strcpy_s(crossing->name, target->type == OBJ_SHIP ? Ships[target->instance].ship_name : "object");
		crossing->is_ship = target->type == OBJ_SHIP;
		crossing->transit_id = transit.id;
		alcubierre_trace("crossing begin transit %d on %s at (%.1f, %.1f, %.1f) cells %d of %d extent %.2f object radius %.1f\n", transit.id,
			crossing->name, target->pos.xyz.x, target->pos.xyz.y, target->pos.xyz.z, reached_count, static_cast<int>(cell_count),
			crossing->cells.front().extent, target->radius);
	}
	crossing->seen = true;

	alc::Vec3 centre_delta;
	alc::Vec3 centre_dv;
	alc::Vec3 rotation;
	alc::Vec3 angular_impulse;
	alc::Vec3 orbital_impulse;
	SCP_vector<alc::Vec3> arms(cell_count);
	SCP_vector<alc::Vec3> cell_dv(cell_count);
	SCP_vector<char> integrated(cell_count, 0);
	double damage_delta = 0.0;
	const alc::Vec3 lab_velocity = alcubierre_to_vec(target->phys_info.vel);
	for (size_t i = 0; i < cell_count; ++i) {
		auto& cell = crossing->cells[i];
		if (reached[i]) {
			alcubierre_cell_note_reach(cell, t0, t1);
		}
		if (cell.pending_time <= 0.0) {
			continue;
		}
		// A cell costs one budget unit per frame interval of time it integrates, so a cell catching up on deferred time
		// cannot take many frames' worth of work in one slot. A frame that has spent nothing yet always takes the cell.
		const int units = alcubierre_cell_budget_units(alcubierre_cell_pending_span(cell), t1 - t0);
		const bool budget_spent = Alcubierre_tide_cells_used > 0 &&
			(Alcubierre_tide_cells_used + units > ALCUBIERRE_TIDE_CELLS_PER_FRAME ||
				Alcubierre_tide_transit_used + units > Alcubierre_tide_transit_limit);
		if (budget_spent) {
			// The budget is spent: the cell keeps its cloud, its crossing and the time it was reached, and is integrated over
			// that time in a later frame.
			++crossing->deferred_cells;
			++Alcubierre_tide_deferred;
			++Alcubierre_tide_transit_deferred;
			if (Alcubierre_tide_first_deferred < 0) {
				Alcubierre_tide_first_deferred = target->signature;
			}
			continue;
		}
		if (!cell.active) {
			alc::crossing_begin(cell.cloud, axes, cell.extent, centre_p);
			cell.active = true;
		}
		Alcubierre_tide_cells_used += units;
		Alcubierre_tide_transit_used += units;
		integrated[i] = 1;
		double from = t0;
		double to = t1;
		alcubierre_cell_take_pending(cell, from, to);
		arms[i] = alcubierre_to_world(target, cell.anchor);
		// The object's place at `from`: the place at the start of this frame, carried back along its lab velocity.
		const alc::Vec3 start = alcubierre_to_vec(target->last_pos) + arms[i] - lab_velocity * (t0 - from) -
			alcubierre_to_vec(transit.drift) * (from - transit.ref_time);
		const alc::CrossingStep step = alc::crossing_advance(field, cell.cloud, from, to, start, centre_p, buffer_in_use);
		cell.integrated_time += to - from;
		centre_delta += step.centre_delta * cell.weight;
		centre_dv += step.centre_dv * cell.weight;
		rotation += step.rotation * cell.weight;
		angular_impulse += step.angular_impulse * cell.weight;
		orbital_impulse += alc::cross(arms[i], step.centre_dv) * cell.weight;
		cell_dv[i] = step.centre_dv;
		damage_delta += cell.weight * step.damage_delta;
		crossing->peak_strain = std::max(crossing->peak_strain, cell.cloud.peak_strain);
	}
	if (buffer_in_use) {
		// The hull centre follows the composite field whether or not a cell is reached: a braced hull is carried as a whole.
		const alc::Vec3 start = alcubierre_to_vec(target->last_pos) - drift_shift;
		const alc::Vec3 v0 = alc::velocity_from_momentum(centre_p, c);
		alc::Vec3 position = start;
		alc::Vec3 momentum = centre_p;
		alc::detail::integrate_mechanics(field, buffer_in_use, t0, t1, position, momentum);
		centre_delta = position - (start + v0 * (t1 - t0));
		centre_dv = alc::velocity_from_momentum(momentum, c) - v0;
		// A carried hull has no orbital impulse of its own: its cells all move with the hull centre, whose change gives no
		// torque about it because the cells are spread evenly round it. What a cell's own change differs from the hull's by
		// does (the field across the hull is not uniform when the buffer is overloaded), at the cell's anchor: that is the
		// part kept, for the cells that were integrated. The cells whose anchor is not set or that were not integrated move with
		// the hull and add nothing. (The sum of every cell's change at its anchor, as for an unbraced hull, is kept for the log
		// only: a uniform change at anchors that lie on the wall's side of the hull would turn the hull.)
		alc::Vec3 literal;
		orbital_impulse = alc::Vec3();
		for (size_t i = 0; i < cell_count; ++i) {
			const auto& cell = crossing->cells[i];
			const alc::Vec3 arm = integrated[i] ? arms[i] : alcubierre_to_world(target, cell.anchor);
			literal += alc::cross(arm, integrated[i] ? cell_dv[i] : centre_dv) * cell.weight;
			if (integrated[i]) {
				orbital_impulse += alc::cross(arms[i], cell_dv[i] - centre_dv) * cell.weight;
			}
		}
		crossing->orbital_applied_peak = std::max(crossing->orbital_applied_peak, alc::length(orbital_impulse));
		crossing->orbital_anchor_peak = std::max(crossing->orbital_anchor_peak, alc::length(literal));
	}
	crossing->damage_paid += damage_delta;
	crossing->shove += centre_delta;
	if (buffer_in_use) {
		crossing->braced = true;
		crossing->s_min = std::min(crossing->s_min, buffer.strength);
		crossing->demand_peak = std::max(crossing->demand_peak, buffer_state->demand);
		crossing->capacity = Ship_info[Ships[target->instance].ship_info_index].alcubierre_buffer_capacity;
	}

	if (target->dock_list) {
		alcubierre_accumulate_assembly(assemblies, target, centre_delta, centre_dv, buffer_in_use != nullptr);
	} else {
		const vec3d displacement = alcubierre_to_vec3d(centre_delta);
		target->pos += displacement;
		target->last_pos += displacement;
		alcubierre_add_velocity(target, centre_dv);
	}

	if (target->flags[Object::Object_Flags::Physics] && !target->dock_list) {
		alcubierre_rotate_orientation(target, rotation);
		const double inertia = 0.4 * target->radius * target->radius;
		const alc::Vec3 delta_omega = angular_impulse * (1.0 / (6.0 * inertia)) + orbital_impulse * (1.0 / inertia);
		vec3d world_omega = alcubierre_to_vec3d(delta_omega), local_omega;
		vm_vec_rotate(&local_omega, &world_omega, &target->orient);
		target->phys_info.rotvel += local_omega;
	}

	// The hull is charged from the running total of the crossing, not from a sum of hits. When the whole hull has taken the
	// ultimate strain the hit is at least what the hull has left, so that the kill path of the target runs.
	const double paid = std::min(crossing->damage_paid, 1.0);
	const bool wreck = alcubierre_is_wreck(target);
	const bool lethal = paid >= 1.0 - 1.0e-9 && !crossing->lethal_sent && !wreck;
	if ((damage_delta > 0.0 || lethal) && !wreck) {
		double amount = crossing->hull_reference * paid - crossing->hull_charged;
		if (lethal) {
			const double margin = 0.01 * crossing->hull_reference + 1.0;
			amount = std::max(amount, static_cast<double>(std::max(target->hull_strength, 0.0f)) + margin);
			crossing->lethal_sent = true;
		}
		if (amount > 0.0) {
			AlcubierreDamage hit;
			hit.target = object_h(target);
			hit.source = source ? object_h(source) : object_h();
			hit.subsystem_generation = crossing->subsystem_generation;
			hit.transit_id = transit.id;
			hit.strain = crossing->peak_strain;
			hit.amount = static_cast<float>(amount);
			hit.lethal = lethal;
			crossing->hull_charged += hit.amount;
			crossing->hull_damage += hit.amount;
			damage.push_back(hit);
		}
	}
}

// ---- Per-frame bookkeeping ---------------------------------------------------------------------

static bool alcubierre_tail_finished(const AlcubierreTransit& transit, double frametime)
{
	if (transit.ship_active) {
		return false;
	}
	const double since_leg = transit.clock - transit.leg_end;
	if (transit.arriving) {
		// Light that crossed the field before it stopped can still reach the camera.
		vec3d anchor = alcubierre_to_vec3d(transit.field.trajectory.anchor + alcubierre_drift_shift(transit));
		const double distance = vm_vec_dist(&Eye_position, &anchor);
		return since_leg > std::max((distance + transit.field.shape.outer()) / transit.field.c + ALCUBIERRE_TAIL_MARGIN,
			ALCUBIERRE_ENGINE_RAMP);
	}
	if (since_leg > transit.tail_cap) {
		return true;
	}
	if (transit.optics_solved && transit.dark_frames > 0) {
		// No lattice point has a root: the whole hull image is gone.
		return transit.dark_frames > 3 && frametime > 0.0;
	}
	if (transit.optics_solved && transit.apparent_distance < 1.0e29) {
		const double pixel = g3_get_hfov(Proj_fov) / std::max(1, gr_screen.max_w);
		return transit.hull_radius / transit.apparent_distance < 0.5 * pixel;
	}
	return false;
}

// One summary line per crossing of a ship: the outcome of the tide and of the buffer.
// Past the ultimate strain the damage no longer grows and the strain is no longer a measure of anything: it is logged as the
// ultimate strain, with the flag saturated.
static double alcubierre_logged_strain(double strain)
{
	return std::min(strain, alc::kUltimateStrain);
}

static int alcubierre_strain_saturated(double strain)
{
	return strain >= alc::kUltimateStrain ? 1 : 0;
}

// The seconds each cell was reached, integrated, dropped (beyond the catch-up cap) and still owed when the crossing ended, summed
// over the cells, and the largest violation over the cells of reached + gaps = integrated + dropped + owed.
struct AlcubierreTideTimes {
	double reached = 0.0;
	double integrated = 0.0;
	double dropped = 0.0;
	double owed = 0.0;
	double worst_error = 0.0;
};

static AlcubierreTideTimes alcubierre_tide_times(const AlcubierreCrossing& crossing)
{
	AlcubierreTideTimes times;
	for (const auto& cell : crossing.cells) {
		const double owed = alcubierre_cell_pending_span(cell);
		times.reached += cell.reach_time;
		times.integrated += cell.integrated_time;
		times.dropped += cell.dropped_time;
		times.owed += owed;
		times.worst_error = std::max(times.worst_error,
			std::fabs(cell.reach_time + cell.gap_time - cell.integrated_time - cell.dropped_time - owed));
	}
	return times;
}

static void alcubierre_log_crossing(const AlcubierreCrossing& crossing)
{
	const AlcubierreTideTimes times = alcubierre_tide_times(crossing);
	alcubierre_trace("crossing end on %s peak strain %.5f saturated %d damage fraction %.4f deferred_cells %d\n", crossing.name,
		alcubierre_logged_strain(crossing.peak_strain), alcubierre_strain_saturated(crossing.peak_strain), crossing.damage_paid,
		crossing.deferred_cells);
	if (crossing.is_ship) {
		alcubierre_buffer_log("Alcubierre buffer: crossing end ship=%s transit=%d braced=%d peak_strain=%.6f saturated=%d damage_fraction=%.5f "
			"hull_damage=%.2f s_min=%.3f demand=%.3f capacity=%.3f shove=%.2f deferred_cells=%d tide_reached=%.6f tide_integrated=%.6f "
			"tide_dropped=%.6f tide_owed=%.6f tide_error=%.2e orbital=%.3f orbital_at_anchors=%.3f\n", crossing.name, crossing.transit_id,
			crossing.braced ? 1 : 0, alcubierre_logged_strain(crossing.peak_strain), alcubierre_strain_saturated(crossing.peak_strain),
			crossing.damage_paid, crossing.hull_damage, crossing.braced ? crossing.s_min : 1.0, crossing.demand_peak, crossing.capacity,
			alc::length(crossing.shove), crossing.deferred_cells, times.reached, times.integrated, times.dropped, times.owed,
			times.worst_error, crossing.orbital_applied_peak, crossing.orbital_anchor_peak);
	}
}

static bool alcubierre_crossing_unseen(const AlcubierreCrossing& crossing)
{
	if (!crossing.seen) {
		alcubierre_log_crossing(crossing);
	}
	return !crossing.seen;
}

static void alcubierre_apply_damage(const SCP_vector<AlcubierreDamage>& damage)
{
	for (const auto& hit : damage) {
		auto* target = hit.target.objp_or_null();
		if (!target || target->flags[Object::Object_Flags::Should_be_dead] ||
			alcubierre_crossing_generation(target) != hit.subsystem_generation) {
			continue;
		}
		auto* source = hit.source.objp_or_null();
		alcubierre_trace("tide transit %d strain peak %.5f saturated %d damage %.2f%s on %s\n", hit.transit_id,
			alcubierre_logged_strain(hit.strain), alcubierre_strain_saturated(hit.strain), hit.amount, hit.lethal ? " lethal" : "",
			target->type == OBJ_SHIP ? Ships[target->instance].ship_name : "object");
		const float hull_before = target->hull_strength;
		alcubierre_damage(target, source, hit.amount);
		// A lethal hit is repeated with what the hull has left until the target is dead: the kill path runs on hull <= 0. A hull
		// that did not go down by the hit (a guardian hull, which the hit leaves at its threshold) is not hit again: every
		// repeat would damage its subsystems and run the damage hooks once more for nothing.
		float hull_last = hull_before;
		for (int attempt = 0; hit.lethal && attempt < ALCUBIERRE_LETHAL_RETRIES; ++attempt) {
			if (hit.target.objp_or_null() != target || target->flags[Object::Object_Flags::Should_be_dead] ||
				alcubierre_crossing_generation(target) != hit.subsystem_generation || !(target->hull_strength > 0.0f) ||
				(target->type == OBJ_SHIP && Ships[target->instance].flags[Ship::Ship_Flags::Dying]) ||
				(target->type == OBJ_SHIP && Ships[target->instance].ship_guardian_threshold > 0) ||
				!(target->hull_strength < hull_last)) {
				break;
			}
			hull_last = target->hull_strength;
			const float amount = target->hull_strength + 1.0f;
			alcubierre_trace("tide transit %d lethal retry %d damage %.2f\n", hit.transit_id, attempt + 1, amount);
			alcubierre_damage(target, source, amount);
			if (auto* counters = alcubierre_perf::counters()) {
				++counters->lethal_retries;
			}
		}
	}
}

// Moves the target of signature `first` to the front of the list, keeping the order of the others in a cycle.
static void alcubierre_rotate_targets(SCP_vector<object_h>& targets, int first)
{
	if (first < 0) {
		return;
	}
	for (size_t i = 0; i < targets.size(); ++i) {
		if (targets[i].sig == first) {
			std::rotate(targets.begin(), targets.begin() + i, targets.end());
			return;
		}
	}
}

static void alcubierre_complete_ready_transit(int id)
{
	auto* transit = alcubierre_find(id);
	if (!transit || !transit->ship_active || !transit->finish_after_mechanics || transit->members.empty()) {
		return;
	}
	auto* objp = transit->members.front().objp_or_null();
	if (!objp || objp->type != OBJ_SHIP || objp->flags[Object::Object_Flags::Should_be_dead]) {
		return; // object deletion aborts its active effect
	}
	auto& shipp = Ships[objp->instance];
	auto* effect = transit->arriving ? shipp.warpin_effect.get() : shipp.warpout_effect.get();
	if (effect && effect->isAlcubierre() && static_cast<const WE_Alcubierre*>(effect)->transitId() == id) {
		effect->warpEnd();
	}
}

static WE_Alcubierre* alcubierre_live_effect(const AlcubierreTransit& transit)
{
	auto* objp = transit.members.empty() ? nullptr : transit.members.front().objp_or_null();
	if (!objp || objp->type != OBJ_SHIP || objp->flags[Object::Object_Flags::Should_be_dead]) {
		return nullptr;
	}
	auto& shipp = Ships[objp->instance];
	auto* effect = transit.arriving ? shipp.warpin_effect.get() : shipp.warpout_effect.get();
	if (!effect || !effect->isAlcubierre() || static_cast<WE_Alcubierre*>(effect)->transitId() != transit.id) {
		return nullptr;
	}
	return static_cast<WE_Alcubierre*>(effect);
}

bool shipfx_alcubierre_prepare_collisions()
{
	bool has_sweep = !Alcubierre_released_this_frame.empty();
	for (auto& transit : Alcubierre_transits) {
		if (transit->interacts()) {
			if (auto* effect = alcubierre_live_effect(*transit)) {
				effect->snapshotCollisionPoses();
				has_sweep = true;
			}
		}
	}
	return has_sweep;
}

bool shipfx_alcubierre_solid_contact(const object* member)
{
	if (!member->flags[Object::Object_Flags::Alcubierre_transit]) {
		return false;
	}
	for (const auto& transit : Alcubierre_transits) {
		if (transit->solid_contact.sig >= 0 && std::any_of(transit->members.begin(), transit->members.end(),
			[member](const auto& handle) { return handle.sig == member->signature; })) {
			return true;
		}
	}
	for (const auto& released : Alcubierre_released_this_frame) {
		if (released.handle.sig == member->signature) {
			return std::any_of(Alcubierre_released_this_frame.begin(), Alcubierre_released_this_frame.end(),
				[&released](const auto& other) { return other.transit_id == released.transit_id && other.impacted; });
		}
	}
	return false;
}

static float alcubierre_transit_collision_prefix(const AlcubierreTransit& transit)
{
	const double interval = transit.clock - transit.previous_clock;
	if (Alcubierre_collision_frame_step <= 0.0f ||
		(interval <= 0.0 && !transit.buffer_contact_pending && !transit.finish_after_mechanics)) {
		return 1.0f; // no current motion to trim (e.g. just captured this frame)
	}
	return static_cast<float>(std::clamp(interval / Alcubierre_collision_frame_step, 0.0, 1.0));
}

float shipfx_alcubierre_collision_prefix(const object* member)
{
	if (!member->flags[Object::Object_Flags::Alcubierre_transit]) {
		return 1.0f;
	}
	for (const auto& transit : Alcubierre_transits) {
		if (transit->ship_active && std::any_of(transit->members.cbegin(), transit->members.cend(),
			[member](const auto& handle) { return handle.sig == member->signature; })) {
			return alcubierre_transit_collision_prefix(*transit);
		}
	}
	return 1.0f; // a released member retains its saved sweep
}

bool shipfx_alcubierre_buffer_precedes_contact(const object* member, float hit_time, bool frame_time)
{
	if (!member->flags[Object::Object_Flags::Alcubierre_transit]) {
		return false;
	}
	for (const auto& transit : Alcubierre_transits) {
		if (transit->ship_active && transit->buffer_contact_pending &&
			(hit_time >= (frame_time ? alcubierre_transit_collision_prefix(*transit) : 1.0f) ||
			 transit->clock <= transit->previous_clock) &&
			std::any_of(transit->members.begin(), transit->members.end(),
				[member](const auto& handle) { return handle.sig == member->signature; })) {
			return true;
		}
	}
	return false;
}

void shipfx_alcubierre_record_solid_collision(const object* member, float hit_time, bool frame_time)
{
	if (!member->flags[Object::Object_Flags::Alcubierre_transit]) {
		return;
	}
	for (auto& transit : Alcubierre_transits) {
		if (transit->noninteractive || transit->solid_contact.sig >= 0) {
			continue;
		}
		for (const auto& handle : transit->members) {
			if (handle.sig == member->signature) {
				transit->solid_contact = handle;
				if (transit->ship_active) {
					// Tide must not integrate the discarded suffix. Ship/ship CCD
					// shares a frame-time chord; the legacy non-ship queries still
					// report a fraction of the native hull's own chord.
					if (frame_time && Alcubierre_collision_frame_step > 0.0f) {
						transit->clock = std::min(transit->clock, transit->previous_clock +
							static_cast<double>(Alcubierre_collision_frame_step) * hit_time);
					} else {
						transit->clock = alc::swept_contact_clock(transit->field.trajectory, alcubierre_to_vec(transit->drift),
							transit->previous_clock, transit->clock, hit_time);
					}
				}
				return;
			}
		}
	}
	for (auto& released : Alcubierre_released_this_frame) {
		if (released.handle.sig == member->signature) {
			released.impacted = true;
			return;
		}
	}
}

void shipfx_alcubierre_sync_solid_contacts()
{
	for (auto& transit : Alcubierre_transits) {
		if (!transit->ship_active || transit->solid_contact.sig < 0) {
			continue;
		}
		auto* impacted = transit->solid_contact.objp_or_null();
		auto* effect = alcubierre_live_effect(*transit);
		if (impacted && effect) {
			effect->preserveCollisionResponse(impacted);
		}
	}
	for (const auto& released : Alcubierre_released_this_frame) {
		if (!released.impacted) {
			continue;
		}
		if (const auto* impacted = released.handle.objp_or_null()) {
			for (const auto& other : Alcubierre_released_this_frame) {
				if (other.transit_id != released.transit_id || other.impacted) {
					continue;
				}
				if (auto* member = other.handle.objp_or_null(); member &&
					!member->flags[Object::Object_Flags::Should_be_dead]) {
					member->pos += impacted->pos - released.planned_pos;
					member->phys_info.vel = impacted->phys_info.vel;
					member->phys_info.desired_vel = member->phys_info.vel;
					member->phys_info.speed = vm_vec_mag(&member->phys_info.vel);
					member->phys_info.fspeed = vm_vec_dot(&member->phys_info.vel, &member->orient.vec.fvec);
					vm_vec_rotate(&member->phys_info.prev_ramp_vel, &member->phys_info.vel, &member->orient);
				}
			}
		}
	}
}

void shipfx_alcubierre_finish_collisions()
{
	SCP_vector<int> ready;
	for (const auto& transit : Alcubierre_transits) {
		if (transit->ship_active && (transit->finish_after_mechanics || transit->solid_contact.sig >= 0 || transit->buffer_contact_pending)) {
			ready.push_back(transit->id);
		}
	}
	for (const int id : ready) {
		auto* transit = alcubierre_find(id);
		if (!transit || !transit->ship_active) {
			continue;
		}
		auto* effect = alcubierre_live_effect(*transit);
		if (!effect) {
			continue;
		}
		auto* objp = transit->members.front().objp_or_null();
		const bool dying = Ships[objp->instance].flags[Ship::Ship_Flags::Dying];
		if (!dying && transit->solid_contact.sig < 0) {
			if (transit->buffer_contact_pending) {
				auto* shipp = &Ships[objp->instance];
				alcubierre_buffer_log("Alcubierre buffer: dropout %s at %.3f s, its hull centre is inside a braced defender\n",
					shipp->ship_name, alcubierre_now());
				if (transit->arriving) {
					effect->warpAbort();
					shipfx_actually_warpin(shipp, objp);
					if (objp == Player_obj && Player && !objp->flags[Object::Object_Flags::Should_be_dead]) {
						hud_subspace_notify_intercepted();
					}
				} else {
					shipfx_interrupt_alcubierre_warpout(objp, AlcubierreInterruption::MetricBuffer);
				}
			} else {
				alcubierre_complete_ready_transit(id);
			}
			continue;
		}
		if (transit->arriving) {
			effect->warpAbort();
			shipfx_actually_warpin(&Ships[objp->instance], objp);
		} else {
			if (objp == Player_obj) {
				HUD_printf("%s", XSTR("Warpout sequence aborted.", 466));
			}
			shipfx_interrupt_alcubierre_warpout(objp);
		}
	}
	for (const auto& released : Alcubierre_released_this_frame) {
		if (auto* member = released.handle.objp_or_null(); member && !shipfx_alcubierre_owns_dock_member(member)) {
			member->flags.remove(Object::Object_Flags::Alcubierre_transit);
		}
	}
	Alcubierre_released_this_frame.clear();
	for (auto& transit : Alcubierre_transits) {
		if (transit->ship_active) {
			if (auto* effect = alcubierre_live_effect(*transit)) {
				effect->clearSweep();
			}
		}
	}
}


void shipfx_alcubierre_process(float frametime)
{
	Alcubierre_collision_frame_step = alcubierre_step_for(frametime);
	if (frametime <= 0.0f) {
		return;
	}
	frametime = Alcubierre_collision_frame_step;
	if (alcubierre_active_fixed_step() > 0.0) {
		static bool announced = false;
		if (!announced) {
			announced = true;
			mprintf(("Alcubierre fixed step: %.6f s per frame\n", static_cast<double>(frametime)));
		}
		Alcubierre_fixed_clock += static_cast<double>(frametime);
	}
	if (!Alcubierre_buffers.empty() || !Alcubierre_transits.empty()) {
		alcubierre_buffer_update();
	}
	if (Alcubierre_transits.empty()) {
		return;
	}
	const std::uint64_t timing_start = timer_get_microseconds();
	const std::uint64_t cycles_start = alcubierre_perf::cycles_now();
	SCP_vector<int> finished;
	bool has_live_transit = false;
	for (auto& transit : Alcubierre_transits) {
		has_live_transit = has_live_transit || transit->interacts();
		if (!transit->ship_active) {
			transit->previous_clock = transit->clock;
			transit->clock += frametime;
		}
		if (auto* bubble = transit->bubble.objp_or_null()) {
			if (transit->visual_only) {
				transit->clock = std::max(0.0, transit->tail_cap - fireball_lifeleft(bubble));
				if (const auto* ship = transit->visual_departing_ship.objp_or_null()) {
					alcubierre_anchor_departure_visual(*transit, *ship);
				}
			} else {
				bubble->pos = alcubierre_lab_center(*transit);
			}
		} else if (transit->visual_only) {
			finished.push_back(transit->id);
			continue;
		}
		if (alcubierre_tail_finished(*transit, frametime)) {
			finished.push_back(transit->id);
		}
	}
	for (int id : finished) {
		alcubierre_remove_transit(id);
	}
	if (!has_live_transit) {
		return; // visual tails need clocks, not prediction or a full-world tide scan
	}

	Alcubierre_tide_cells_used = 0;
	Alcubierre_tide_deferred = 0;
	Alcubierre_tide_first_deferred = -1;
	Alcubierre_catchup_dropped = 0.0;
	SCP_vector<AlcubierreDropout> dropouts;
	{
		const std::uint64_t buffer_start = timer_get_microseconds();
		const std::uint64_t buffer_cycles = alcubierre_perf::cycles_now();
		alcubierre_buffer_prepare(frametime, dropouts);
		alcubierre_perf::add_cpu(alcubierre_perf::CPU_BUFFER, static_cast<double>(timer_get_microseconds() - buffer_start),
			buffer_cycles != 0 ? alcubierre_perf::cycles_now() - buffer_cycles : 0);
	}
	alcubierre_buffer_clip_transits(dropouts);
	alcubierre_perf::add_cpu(alcubierre_perf::CPU_PROCESS, static_cast<double>(timer_get_microseconds() - timing_start),
		cycles_start != 0 ? alcubierre_perf::cycles_now() - cycles_start : 0);
}

void shipfx_alcubierre_process_tide(float frametime)
{
	if (Alcubierre_transits.empty()) {
		return;
	}
	const std::uint64_t timing_start = timer_get_microseconds();
	const std::uint64_t cycles_start = alcubierre_perf::cycles_now();
	const unsigned long long steps_start = alc::g_particle_steps;
	const double step = alcubierre_step_for(frametime);
	SCP_vector<AlcubierreTransit*> tiding;
	for (auto& transit : Alcubierre_transits) {
		if (transit->interacts() && transit->clock > transit->previous_clock) {
			tiding.push_back(transit.get());
		}
	}

	if (tiding.empty()) {
		return;
	}

	SCP_vector<object_h> targets;
	{
		for (auto* obj = GET_FIRST(&obj_used_list); obj != END_OF_LIST(&obj_used_list); obj = GET_NEXT(obj)) {
			if (alcubierre_can_affect(obj) && !alcubierre_is_transit_member(obj)) {
				targets.emplace_back(obj);
			}
		}
	}

	// The object whose cells the budget skipped first in the last frame starts the budget in this one, so that no object is
	// always the one that waits.
	alcubierre_rotate_targets(targets, Alcubierre_tide_resume);

	// Damage is collected here and applied afterwards: damage hooks can run script that changes the registry.
	SCP_vector<AlcubierreDamage> damage;
	// While the budget is short (it skipped cells in the last frame) the transits take it in turn: the order is turned by one place
	// every frame, and each is allowed its share of what is left (the budget over the transits still to come), so that none of
	// them waits for another to be done. Otherwise the transits are served in their order and without a limit of their own.
	const bool short_budget = Alcubierre_tide_pressure && tiding.size() > 1;
	if (short_budget) {
		std::rotate(tiding.begin(), tiding.begin() + (Alcubierre_tide_rotation % tiding.size()), tiding.end());
		++Alcubierre_tide_rotation;
	}
	for (size_t place = 0; place < tiding.size(); ++place) {
		AlcubierreTransit* transit = tiding[place];
		const int left = ALCUBIERRE_TIDE_CELLS_PER_FRAME - Alcubierre_tide_cells_used;
		const int turns = static_cast<int>(tiding.size() - place);
		Alcubierre_tide_transit_limit = short_budget ? (std::max(left, 0) + turns - 1) / turns : ALCUBIERRE_TIDE_CELLS_PER_FRAME;
		Alcubierre_tide_transit_used = 0;
		Alcubierre_tide_transit_deferred = 0;
		const double t0 = transit->previous_clock;
		const double t1 = transit->clock;
		auto* source = transit->members.empty() ? nullptr : transit->members.front().objp_or_null();
		SCP_vector<AlcubierreAssemblyMotion> assemblies;
		for (auto& crossing : transit->crossings) {
			crossing.seen = false;
		}
		for (const auto& candidate : targets) {
			auto* target = candidate.objp_or_null();
			if (!target || target->flags[Object::Object_Flags::Should_be_dead]) {
				continue;
			}
			const vec3d target_end = alcubierre_target_prefix_end(target, t1 - t0, step);
			if (alcubierre_reaches_path(*transit, target->last_pos, target_end, t0, t1, alcubierre_tide_prefilter(target)) ||
				alcubierre_target_owed(*transit, target)) {
				alcubierre_apply_tide(*transit, target, source, target_end, t0, t1, damage, assemblies);
			}
		}
		alcubierre_apply_assembly_motion(assemblies);
		transit->crossings.erase(std::remove_if(transit->crossings.begin(), transit->crossings.end(),
			alcubierre_crossing_unseen), transit->crossings.end());
		transit->previous_clock = transit->clock;
		if (auto* counters = alcubierre_perf::counters()) {
			counters->transits.push_back({transit->id, Alcubierre_tide_transit_used, Alcubierre_tide_transit_deferred});
		}
	}
	alcubierre_apply_damage(damage);

	Alcubierre_tide_resume = Alcubierre_tide_first_deferred;
	Alcubierre_tide_pressure = Alcubierre_tide_deferred > 0;
	if (Alcubierre_tide_deferred > 0) {
		alcubierre_trace("tide budget: %d cells deferred this frame, %d integrated, limit %d\n", Alcubierre_tide_deferred,
			Alcubierre_tide_cells_used, ALCUBIERRE_TIDE_CELLS_PER_FRAME);
	}
	if (auto* counters = alcubierre_perf::counters()) {
		counters->tide_cells += Alcubierre_tide_cells_used;
		counters->tide_deferred += Alcubierre_tide_deferred;
		counters->catchup_dropped_s += Alcubierre_catchup_dropped;
		counters->rk4_steps += alc::g_particle_steps - steps_start;
	}
	alcubierre_record_timing(Alcubierre_process_timing, "mechanics", static_cast<double>(timer_get_microseconds() - timing_start));
	alcubierre_perf::add_cpu(alcubierre_perf::CPU_PROCESS, static_cast<double>(timer_get_microseconds() - timing_start),
		cycles_start != 0 ? alcubierre_perf::cycles_now() - cycles_start : 0);
}

// ---- Warp effect -------------------------------------------------------------------------------

bool WE_Alcubierre::captureMembers(object* objp)
{
	members.push_back({object_h(objp), objp->flags[Object::Object_Flags::Physics], objp->flags[Object::Object_Flags::Collides]});
	for (size_t i = 0; i < members.size(); ++i) {
		auto* member = members[i].handle.objp();
		for (auto* link = member->dock_list; link; link = link->next) {
			auto* dockee = link->docked_objp;
			bool visited = false;
			for (const auto& saved : members) {
				visited |= saved.handle.sig == dockee->signature;
			}
			if (!visited) {
				members.push_back({object_h(dockee), dockee->flags[Object::Object_Flags::Physics], dockee->flags[Object::Object_Flags::Collides]});
			}
		}
	}
	// A player docked to the departing NPC must not inherit the scripted exemption.
	noninteractive = noninteractive && std::none_of(members.cbegin(), members.cend(), [](const auto& saved) {
		const auto* member = saved.handle.objp();
		return member == Player_obj || member->flags[Object::Object_Flags::Player_ship];
	});
	// Claim atomically on the main thread, including conventional departures/arrivals.
	// An arrival's non-leader flags belong to its leader, not to individual effects.
	for (const auto& saved : members) {
		const auto* member = saved.handle.objp();
		if (shipfx_alcubierre_owns_dock_member(member) ||
		    (member->type == OBJ_SHIP && member != objp &&
		     (Ships[member->instance].flags[Ship::Ship_Flags::Depart_warp] ||
		      Ships[member->instance].is_arriving(ship::warpstage::BOTH, true)))) {
			members.clear();
			return false;
		}
	}
	for (const auto& saved : members) {
		auto* member = saved.handle.objp();
		auto flags = member->flags;
		flags.remove(Object::Object_Flags::Physics);
		flags.set(Object::Object_Flags::Alcubierre_transit);
		if (noninteractive) {
			flags.remove(Object::Object_Flags::Collides);
		}
		obj_set_flags(member, flags);
	}
	return true;
}

bool WE_Alcubierre::membersStillDocked(const object* root) const
{
	if (members.size() == 1) {
		return !root->dock_list && members.front().handle.sig == root->signature;
	}
	SCP_vector<const object*> assembly;
	alcubierre_collect_assembly(root, assembly);
	return assembly.size() == members.size() && std::all_of(assembly.cbegin(), assembly.cend(), [this](const object* obj) {
		return std::any_of(members.cbegin(), members.cend(), [obj](const auto& saved) {
			return saved.handle.sig == obj->signature && !obj->flags[Object::Object_Flags::Should_be_dead];
		});
	});
}

// Keep the impulse and contact pose produced by the normal collision solver.
// A docked group translates together; no exit-position or hull-bounds nudge.
void WE_Alcubierre::snapshotCollisionPoses()
{
	for (auto& saved : members) {
		if (auto* member = saved.handle.objp_or_null()) {
			// The root may move a follower before the follower's own object
			// update would otherwise snapshot its old pose.
			if (saved.has_sweep) {
				member->last_pos = saved.sweep_start;
				member->last_orient = saved.sweep_orientation;
			}
			saved.pre_collision_pose = member->pos;
		}
	}
}

void WE_Alcubierre::clearSweep()
{
	for (auto& saved : members) {
		saved.has_sweep = false;
	}
}

void WE_Alcubierre::preserveCollisionResponse(const object* impacted)
{
	const auto saved_impact = std::find_if(members.cbegin(), members.cend(), [impacted](const auto& saved) {
		return saved.handle.sig == impacted->signature;
	});
	if (saved_impact == members.cend()) {
		return;
	}
	const vec3d delta = impacted->pos - saved_impact->pre_collision_pose;
	for (const auto& saved : members) {
		if (auto* member = saved.handle.objp_or_null(); member && member != impacted &&
			!member->flags[Object::Object_Flags::Should_be_dead]) {
			member->pos += delta;
			member->phys_info.vel = impacted->phys_info.vel;
		}
	}
}

void WE_Alcubierre::releaseMembers()
{
	// The hull rides at rest in the field frame, so when the field stops carrying it the lab velocity is the drift.
	const auto* transit = alcubierre_find(transit_id);
	for (const auto& saved : members) {
		if (auto* member = saved.handle.objp_or_null()) {
			if (saved.has_sweep) {
				member->last_pos = saved.sweep_start;
				member->last_orient = saved.sweep_orientation;
			}
			if (transit && transit->solid_contact.sig < 0) {
				member->phys_info.vel = transit->drift;
			}
			member->phys_info.speed = vm_vec_mag(&member->phys_info.vel);
			member->phys_info.fspeed = vm_vec_dot(&member->phys_info.vel, &member->orient.vec.fvec);
			if (m_direction == WarpDirection::WARP_IN && OBJ_INDEX(member) != m_objnum && member->type == OBJ_SHIP) {
				// A detached follower is no longer visited by the leader's arrival cleanup.
				auto& flags = Ships[member->instance].flags;
				flags.remove(Ship::Ship_Flags::Arriving_stage_1_dock_follower);
				flags.remove(Ship::Ship_Flags::Arriving_stage_2_dock_follower);
			}
			auto flags = member->flags;
			flags.set(Object::Object_Flags::Physics, saved.physics);
			if (noninteractive) {
				flags.set(Object::Object_Flags::Collides, saved.collides);
				member->last_pos = member->pos; // do not sweep the protected chord on release
				member->last_orient = member->orient;
			}
			if (saved.has_sweep) {
				Alcubierre_released_this_frame.push_back({saved.handle, transit_id, member->pos});
			} else {
				flags.remove(Object::Object_Flags::Alcubierre_transit);
			}
			obj_set_flags(member, flags);
			obj_collide_obj_cache_stale(member);
			member->phys_info.desired_vel = member->phys_info.vel;
			vm_vec_rotate(&member->phys_info.prev_ramp_vel, &member->phys_info.vel, &member->orient);
		}
	}
	members.clear();
}

vec3d WE_Alcubierre::center() const
{
	return Objects[m_objnum].pos + center_offset;
}

void WE_Alcubierre::applyPose(AlcubierreTransit& transit, double time, bool record_sweep)
{
	if (record_sweep) {
		for (auto& saved : members) {
			if (const auto* member = saved.handle.objp_or_null()) {
				saved.sweep_start = member->pos;
				saved.sweep_orientation = member->orient;
				saved.has_sweep = true;
			}
		}
	}
	auto& obj = Objects[m_objnum];
	transit.previous_clock = transit.clock;
	transit.clock = time;
	const vec3d lab_center = alcubierre_lab_center(transit);
	vm_vec_sub(&obj.pos, &lab_center, &center_offset);
	obj.orient = transit.heading;
	// The field prescribes the swept pose, not local hull momentum.
	const vec3d velocity = transit.drift;
	obj.phys_info.vel = velocity;
	obj.phys_info.speed = vm_vec_mag(&velocity);
	obj.phys_info.fspeed = vm_vec_dot(&velocity, &transit.heading.vec.fvec);
	dock_move_docked_objects_to(&obj);
	for (const auto& saved : members) {
		if (auto* member = saved.handle.objp_or_null(); member && member != &obj) {
			member->phys_info.vel = velocity;
			member->phys_info.speed = obj.phys_info.speed;
			member->phys_info.fspeed = vm_vec_dot(&velocity, &member->orient.vec.fvec);
		}
	}
}

void WE_Alcubierre::setInterceptPose(AlcubierreTransit& transit, double time)
{
	const double sweep_start = transit.previous_clock;
	applyPose(transit, time);
	transit.previous_clock = sweep_start;
}

int WE_Alcubierre::warpStart()
{
	if (!isValid() || active) {
		return 0;
	}
	auto* obj = &Objects[m_objnum];
	auto& ship = Ships[m_shipnum];
	auto& ship_class = Ship_info[m_ship_info_index];
	const auto& params = Warp_params[m_warp_params_index];
	const bool arriving = m_direction == WarpDirection::WARP_IN;
	const bool docked = object_is_docked(obj);
	const float length = docked ? 2.0f * dock_calc_max_semilatus_rectum_parallel_to_axis(obj, Z_AXIS) :
		ship_class_get_length(&ship_class);
	const float time = params.time > 0 ? params.time / 1000.0f :
		(params.speed > 0.0f ? std::max(5.0f, length * 0.75f) / params.speed :
			std::clamp(1.5f + length * 0.002f, 1.5f, 7.0f));
	const bool manual_departure = !arriving && obj == Player_obj && Player &&
		Player->control_mode == PCM_WARPOUT_STAGE1 && !Warpout_forced;
	const double authored_time = std::clamp(time, 0.2f, 60.0f);
	double travel_time = manual_departure ? alc::manual_departure_seconds(authored_time) : authored_time;
	double lead_time = alc::kDepartureLeadTime;

	vec3d local_center;
	if (docked) {
		dock_calc_docked_actual_center(&local_center, obj);
	} else {
		ship_class_get_actual_center(&ship_class, &local_center);
	}
	vm_vec_unrotate(&center_offset, &local_center, &obj->orient);

	// Everything captureMembers moves has to sit inside r_in, so the radius comes from the whole assembly.
	noninteractive = !arriving && ship.cue_warpout_visual_only && !(Game_mode & GM_MULTIPLAYER);
	if (!captureMembers(obj)) {
		return 0;
	}
	if (noninteractive) {
		// Match the conventional non-gate NPC timeout: approach plus crossing, not portal closing.
		const float half_length = length * 0.5f;
		const float conventional_speed = ship_get_warpout_speed(obj, &ship_class, half_length, length);
		const float crossing = shipfx_calculate_warp_time(obj, WarpDirection::WARP_OUT, half_length, length);
		if (std::isfinite(conventional_speed) && conventional_speed > 0.0f && std::isfinite(crossing) && crossing > 0.0f) {
			const float approach_distance = ship_class.is_huge_ship() ? half_length :
				conventional_speed * SHIPFX_WARP_DELAY + half_length * 0.5f;
			const double deadline = std::clamp(static_cast<double>(approach_distance / conventional_speed + crossing), 0.2, 60.0);
			lead_time = std::min(alc::kDepartureLeadTime, deadline * 0.4);
			travel_time = deadline - lead_time;
		}
	}
	active = true;
	elapsed = 0.0;
	moving = false;
	float hull_radius = obj->radius;
	if (docked) {
		const vec3d assembly_center = obj->pos + center_offset;
		for (const auto& saved : members) {
			if (auto* member = saved.handle.objp_or_null()) {
				hull_radius = std::max(hull_radius, vm_vec_dist(&member->pos, &assembly_center) + member->radius);
			}
		}
	}
	const float bubble_radius = std::max(params.radius, hull_radius * 1.35f);

	auto transit = std::make_unique<AlcubierreTransit>();
	transit->id = Alcubierre_next_id++;
	transit->arriving = arriving;
	transit->noninteractive = noninteractive;
	transit->heading = obj->orient;
	transit->body = alcubierre_to_frame(obj->orient);
	transit->hull_radius = hull_radius;
	transit->drift = obj->phys_info.vel;
	if (arriving) {
		const auto entry = ship_registry_get(ship.ship_name);
		if (entry && entry->has_p_objp()) {
			transit->drift = obj->orient.vec.fvec * (ship_class.max_speed * entry->p_objp()->initial_velocity / 100.0f);
		}
	}
	// The field is written in the frame of the drift, which is limited to 0.05 c (MODEL.md section 2).
	const float drift_limit = static_cast<float>(0.05 * alc::kGameLightSpeed);
	const float drift_speed = vm_vec_mag(&transit->drift);
	if (drift_speed > drift_limit) {
		vm_vec_scale(&transit->drift, drift_limit / drift_speed);
	}
	const alc::Vec3 anchor = alcubierre_to_vec(obj->pos + center_offset);
	const alc::Vec3 heading = alcubierre_to_vec(obj->orient.vec.fvec);
	transit->field.shape.kind = alc::ShapeKind::CompactPoly;
	transit->field.shape.radius = bubble_radius;
	transit->field.c = alc::kGameLightSpeed;
	if (arriving) {
		transit->field.trajectory = alc::make_arrival(anchor, heading, 0.0, travel_time);
		transit->ref_time = travel_time;
		transit->leg_end = travel_time;
		transit->hull_exist_min = 0.0;
	} else {
		transit->field.trajectory = alc::make_departure(anchor, heading, 0.0, travel_time,
			alc::kDefaultBetaPeak, alc::kGameLightSpeed, lead_time);
		transit->ref_time = 0.0;
		transit->leg_end = lead_time + travel_time;
		transit->tail_cap = 2.0 * travel_time + 10.0;
	}

	if (arriving) {
		ship.flags.set(Ship::Ship_Flags::Arriving_stage_1);
		if (docked) {
			dock_function_info info;
			dock_evaluate_all_docked_objects(obj, &info, object_set_arriving_stage1_ndl_flag_helper);
		}
	} else {
		ship.flags.set(Ship::Ship_Flags::Depart_warp);
	}

	// Body-frame bounding box of the whole assembly about the bubble centre.
	alc::Vec3 box_min{1.0e30, 1.0e30, 1.0e30}, box_max{-1.0e30, -1.0e30, -1.0e30};
	const alc::Vec3 centre_world = anchor;
	for (const auto& saved : members) {
		auto* member = saved.handle.objp_or_null();
		if (!member || member->type != OBJ_SHIP) {
			continue;
		}
		const auto* pm = model_get(Ship_info[Ships[member->instance].ship_info_index].model_num);
		if (!pm) {
			continue;
		}
		for (int corner = 0; corner < 8; ++corner) {
			vec3d local, world;
			local.xyz.x = (corner & 1) ? pm->maxs.xyz.x : pm->mins.xyz.x;
			local.xyz.y = (corner & 2) ? pm->maxs.xyz.y : pm->mins.xyz.y;
			local.xyz.z = (corner & 4) ? pm->maxs.xyz.z : pm->mins.xyz.z;
			vm_vec_unrotate(&world, &local, &member->orient);
			world += member->pos;
			const alc::Vec3 body = alc::to_body(transit->body, alcubierre_to_vec(world) - centre_world);
			box_min = {std::min(box_min.x, body.x), std::min(box_min.y, body.y), std::min(box_min.z, body.z)};
			box_max = {std::max(box_max.x, body.x), std::max(box_max.y, body.y), std::max(box_max.z, body.z)};
		}
	}
	if (box_min.x > box_max.x) {
		const double r = hull_radius;
		box_min = {-r, -r, -r};
		box_max = {r, r, r};
	}
	const alc::Vec3 pad = (box_max - box_min) * 0.03 + alc::Vec3{1.0, 1.0, 1.0};
	box_min = box_min - pad;
	box_max = box_max + pad;
	for (auto& set : transit->optics) {
		set.box_min = alcubierre_to_vec3d(box_min);
		set.box_max = alcubierre_to_vec3d(box_max);
	}
	for (const auto& saved : members) {
		transit->members.push_back(saved.handle);
	}

	alcubierre_trace("transit %d: %s %s radius %.1f object radius %.1f leg %.2f s length %.0f u anchor (%.0f, %.0f, %.0f) heading (%.3f, %.3f, %.3f)\n",
		transit->id, ship.ship_name, arriving ? "arrives" : "departs", bubble_radius, hull_radius, travel_time,
		transit->field.trajectory.leg_length(), anchor.x, anchor.y, anchor.z, heading.x, heading.y, heading.z);
	transit_id = transit->id;
	auto* registered = transit.get();
	Alcubierre_transits.push_back(std::move(transit));
	applyPose(*registered, 0.0);
	if (arriving) {
		// The editor waypoint is the destination, not a physical segment to
		// sweep backward to the spawn point.
		for (const auto& saved : members) {
			if (auto* member = saved.handle.objp_or_null()) {
				member->last_pos = member->pos;
				member->last_orient = member->orient;
			}
		}
	}

	auto bubble_pos = alcubierre_lab_center(*registered);
	const int asset = fireball_info_lookup("Alcubierre Bubble");
	const int number = fireball_create(&bubble_pos, asset >= 0 ? asset : FIREBALL_WARP, FIREBALL_WARP_EFFECT,
		m_objnum, bubble_radius, false, nullptr, 1.0e6f, m_ship_info_index, &registered->heading, 0,
		FBF_WARP_ALCUBIERRE, params.snd_start, params.snd_end, ALCUBIERRE_TRANSITION_TIME,
		ALCUBIERRE_TRANSITION_TIME);
	if (number >= 0) {
		registered->bubble = object_h(number);
		fireball_set_alcubierre_transit(&Objects[number], registered->id);
	}
	if (!arriving && Player_obj && m_objnum == OBJ_INDEX(Player_obj)) {
		HUD_printf(NOX("Subspace drive engaged"));
	}
	alcubierre_notify_transition(obj, arriving, true);
	return 1;
}

int WE_Alcubierre::warpFrame(float frametime)
{
	if (!active) {
		return 0;
	}
	auto* transit = alcubierre_find(transit_id);
	if (!transit || !membersStillDocked(&Objects[m_objnum])) {
		if (m_direction == WarpDirection::WARP_OUT) {
			shipfx_interrupt_alcubierre_warpout(&Objects[m_objnum]);
		} else {
			warpAbort();
			shipfx_actually_warpin(&Ships[m_shipnum], &Objects[m_objnum]);
		}
		return 0;
	}
	const double step = alcubierre_step_for(frametime);
	if (transit->finish_after_mechanics || step <= 0.0) {
		return 1; // never overwrite a pending final interval (including on a paused step)
	}
	const bool arriving = m_direction == WarpDirection::WARP_IN;
	const double lead_time = arriving ? 0.0 : transit->field.trajectory.lead_time;
	elapsed = std::min(elapsed + step, transit->leg_end);
	auto* obj = &Objects[m_objnum];
	if (!moving && elapsed >= lead_time) {
		moving = true;
		if (arriving) {
			auto& ship = Ships[m_shipnum];
			ship.flags.remove(Ship::Ship_Flags::Arriving_stage_1);
			ship.flags.set(Ship::Ship_Flags::Arriving_stage_2);
			if (object_is_docked(obj)) {
				dock_function_info info;
				dock_evaluate_all_docked_objects(obj, &info, object_remove_arriving_stage1_ndl_flag_helper);
				dock_evaluate_all_docked_objects(obj, &info, object_set_arriving_stage2_ndl_flag_helper);
			}
		} else if (obj == Player_obj && Player->control_mode == PCM_WARPOUT_STAGE2) {
			gameseq_post_event(GS_EVENT_PLAYER_WARPOUT_DONE_STAGE2);
		}
	}
	applyPose(*transit, elapsed, !transit->noninteractive);
	if (transit->noninteractive) {
		// No sweep or tide pass will consume this interval. The common post-physics pass still completes it.
		transit->previous_clock = transit->clock;
	}
	transit->finish_after_mechanics = elapsed >= transit->leg_end;
	return 1;
}

void WE_Alcubierre::warpAbort()
{
	if (!active) {
		return;
	}
	active = false;
	releaseMembers();
	alcubierre_remove_transit(transit_id);
}

int WE_Alcubierre::warpEnd()
{
	if (!active) {
		return 0;
	}
	auto* obj = &Objects[m_objnum];
	const object_h source(obj);
	const bool arriving = m_direction == WarpDirection::WARP_IN;
	const int completed_transit_id = transit_id;
	auto* transit = alcubierre_find(completed_transit_id);
	if (!transit || !transit->finish_after_mechanics || transit->clock != transit->leg_end || transit->previous_clock < transit->clock) {
		return 0; // only the post-physics pass can commit this completion
	}
	if (!membersStillDocked(obj)) {
		if (arriving) {
			warpAbort();
			shipfx_actually_warpin(&Ships[m_shipnum], obj);
		} else {
			shipfx_interrupt_alcubierre_warpout(obj);
		}
		return 0;
	}
	transit->ship_active = false;
	transit->finish_after_mechanics = false;
	transit->despawn_clock = transit->clock;
	for (const auto& crossing : transit->crossings) {
		alcubierre_log_crossing(crossing);
	}
	transit->crossings.clear();
	if (!arriving) {
		alcubierre_snapshot_proxy(*transit);
	}
	if (auto* bubble = transit->bubble.objp_or_null()) {
		fireball_alcubierre_leg_end(bubble);
	}
	active = false;
	releaseMembers();
	const int result = WarpEffect::warpEnd();
	// The completion hook may replace this effect. Do not access members beyond that call.
	if (auto* live = source.objp_or_null(); live && live->type == OBJ_SHIP) {
		if (!arriving && !live->flags[Object::Object_Flags::Should_be_dead]) {
			if (auto* finished = alcubierre_find(completed_transit_id)) {
				alcubierre_clear_proxies(*finished);
			}
			shipfx_recover_interrupted_alcubierre_departure(live, AlcubierreInterruption::Failed);
		}
		alcubierre_notify_transition(live, arriving, false);
	}
	return result;
}

int WE_Alcubierre::getWarpPosition(vec3d* output) const
{
	if (!isValid()) {
		return 0;
	}
	const auto* transit = alcubierre_find(transit_id);
	const float radius = transit ? static_cast<float>(transit->field.shape.radius) : 0.0f;
	*output = center() + Objects[m_objnum].orient.vec.fvec * radius;
	return 1;
}

static int alcubierre_start_departure_visual(const object* portal, const object& ship, float effect_time,
	float open_time, float radius)
{
	const auto& heading = ship.orient;
	// This entry is only a background lens. The stock portal object keeps its own clock and audio.
	auto transit = std::make_unique<AlcubierreTransit>();
	transit->id = Alcubierre_next_id++;
	transit->ship_active = false;
	transit->visual_only = true;
	transit->heading = heading;
	transit->body = alcubierre_to_frame(heading);
	transit->field.shape.kind = alc::ShapeKind::CompactPoly;
	transit->field.shape.radius = radius;
	transit->field.c = alc::kGameLightSpeed;
	const double duration = std::max(0.25, static_cast<double>(effect_time - open_time * 0.5f));
	const double peak = std::min(0.65 * transit->field.c, 4.0 * radius / duration);
	const auto forward = alcubierre_to_vec(heading.vec.fvec);
	transit->field.trajectory = alc::make_departure(alcubierre_to_vec(ship.pos), forward, 0.0, duration,
		peak / transit->field.c, transit->field.c, open_time * 0.5);
	transit->visual_departing_ship = object_h(OBJ_INDEX(&ship));
	transit->tail_cap = effect_time;
	transit->bubble = object_h(OBJ_INDEX(portal));
	const int id = transit->id;
	Alcubierre_transits.push_back(std::move(transit));
	fireball_set_alcubierre_transit(portal, id, true);
	return id;
}

void WE_Default::warpAbort()
{
	if (m_visual_transit >= 0) {
		alcubierre_remove_transit(m_visual_transit);
		m_visual_transit = -1;
	}
}

int WE_Default::warpStart()
{
	warpAbort();
	if (!this->isValid())
		return 0;

	if (m_direction == WarpDirection::WARP_OUT && m_objnum == OBJ_INDEX(Player_obj))
	{
		HUD_printf(NOX("Subspace drive engaged"));
	}

	auto objp = &Objects[m_objnum];
	auto shipp = &Ships[objp->instance];

	// see if we have a valid Knossos device
	if ((m_direction == WarpDirection::WARP_IN) && shipfx_special_warp_objnum_valid(shipp->special_warpin_objnum))
	{
		m_portal_objnum = shipp->special_warpin_objnum;
	}
	else if ((m_direction == WarpDirection::WARP_OUT) && shipfx_special_warp_objnum_valid(shipp->special_warpout_objnum))
	{
		m_portal_objnum = shipp->special_warpout_objnum;
	}

	// knossos warpout only valid in single player
	if (m_portal_objnum >= 0 && Game_mode & GM_MULTIPLAYER)
	{
		mprintf(("special warpout only for single player\n"));
		m_portal_objnum = -1;
	}

	auto portal_objp = (m_portal_objnum < 0) ? nullptr : &Objects[m_portal_objnum];
	auto sip = &Ship_info[m_ship_info_index];
	const auto params = &(m_visual_alcubierre ? shipfx_departure_warp_params(*shipp) :
		shipfx_runtime_warp_params(m_warp_params_index));

	// determine the correct center of the model (which may not be the model's origin)
	if (object_is_docked(objp))
		dock_calc_docked_actual_center(&actual_local_center, objp);
	else
		ship_class_get_actual_center(sip, &actual_local_center);

	// determine the half-length and the warping distance (which is actually the full length)
	if (object_is_docked(objp))
	{
		// we need to get the longitudinal radius of our ship, so find the semilatus rectum along the Z-axis
		half_length = dock_calc_max_semilatus_rectum_parallel_to_axis(objp, Z_AXIS);
		warping_dist = 2.0f * half_length;
	}
	else
	{
		warping_dist = ship_class_get_length(sip);
		half_length = 0.5f * warping_dist;
	}

	// determine the warping time
	warping_time = shipfx_calculate_warp_time(objp, m_direction, half_length, warping_dist);

	// determine the warping speed
	if (m_direction == WarpDirection::WARP_OUT)
		warping_speed = ship_get_warpout_speed(objp, sip, half_length, warping_dist);
	else
		warping_speed = warping_dist / warping_time;

	// done with initial computation; now set up the warp effect

	float open_time, close_time;
	if (m_direction == WarpDirection::WARP_IN)
	{
		// first determine the world center in relation to its position
		vm_vec_unrotate(&pos, &actual_local_center, &objp->orient);
		vm_vec_add2(&pos, &objp->pos);

		// now project the warp effect forward
		vm_vec_scale_add( &pos, &pos, &objp->orient.vec.fvec, half_length );

		// for arrivals, opening and closing times are both SHIPFX_WARP_DELAY
		open_time = close_time = SHIPFX_WARP_DELAY;
	}
	else
	{
		// for departures, the opening time is the time it takes for the ship to actually approach the warp effect
		// (even if Volition likely intended or assumed that the opening time is always SHIPFX_WARP_DELAY, this is a consequence of the warp effect sequence)
		// and the closing time is SHIPFX_WARP_DELAY as normal
		compute_warpout_stuff(&open_time, &pos);
		close_time = SHIPFX_WARP_DELAY;

		// turn off warpin physics in case we're jumping out immediately
		objp->phys_info.flags &= ~PF_SUPERCAP_WARP_IN;

		// maybe turn on warpout physics
		if (params->supercap_warp_physics) {
			objp->phys_info.flags |= PF_SUPERCAP_WARP_OUT;
		}
	}

	// Effect time is the time to start, warping_time for ship to go thru, and the time to go away.
	float effect_time = open_time + warping_time + close_time;

	radius = shipfx_calculate_effect_radius(objp, m_direction);
	// cap radius to size of knossos
	if (portal_objp != nullptr)
	{
		// cap radius to size of knossos
		radius = MIN(radius, 0.8f*portal_objp->radius);
	}

	// select the fireball we use
	int fireball_type = FIREBALL_WARP;
	if ((portal_objp != nullptr) || (params->warp_type == WT_KNOSSOS) || (m_direction == WarpDirection::WARP_OUT && params->warp_type == WT_DEFAULT_THEN_KNOSSOS))
		fireball_type = FIREBALL_KNOSSOS;
	else if (params->warp_type & WT_DEFAULT_WITH_FIREBALL)
		fireball_type = params->warp_type & WT_FLAG_MASK;

	// create fireball
	int warp_objnum = fireball_create(&pos, fireball_type, FIREBALL_WARP_EFFECT, m_objnum, radius, (m_direction == WarpDirection::WARP_OUT), nullptr, effect_time, m_ship_info_index, nullptr, 0, 0, params->snd_start, params->snd_end, open_time, close_time);

	//WMC - bail
	// JAS: This must always be created, if not, just warp the ship in/out
	if (warp_objnum < 0)
	{
		this->warpEnd();
		return 0;
	}

	fvec = Objects[warp_objnum].orient.vec.fvec;
	if (m_visual_alcubierre && m_portal_objnum < 0 && gr_is_capable(gr_capability::CAPABILITY_DISTORTION)) {
		m_visual_transit = alcubierre_start_departure_visual(&Objects[warp_objnum], *objp, effect_time, open_time, radius);
	}

	stage_time_start = total_time_start = timestamp();
	if (m_direction == WarpDirection::WARP_IN)
	{
		stage_duration[1] = fl2i(open_time*1000.0f);
		stage_duration[2] = fl2i(warping_time*1000.0f);
		stage_time_end = timestamp(stage_duration[1]);
		total_time_end = stage_duration[1] + stage_duration[2];
		shipp->flags.set(Ship::Ship_Flags::Arriving_stage_1);
		// dock leader needs to handle dockees
		if (object_is_docked(objp)) {
			Assertion(shipp->flags[Ship::Ship_Flags::Dock_leader], "The docked ship warping in (%s) should only be the dock leader at this point!\n", shipp->ship_name);
			dock_function_info dfi;
			dock_evaluate_all_docked_objects(objp, &dfi, object_set_arriving_stage1_ndl_flag_helper);
		}
	}
	else if (m_direction == WarpDirection::WARP_OUT)
	{
        shipp->flags.set(Ship::Ship_Flags::Depart_warp);

		// calculate the time when ship is completely warped out or warped in
		if ( objp == Player_obj )	{
			total_time_end = timestamp(fl2i(effect_time*1000.0f));
		} else {
			total_time_end = timestamp(fl2i((open_time+warping_time)*1000.0f));
		}

		// This is a hack to make the ship go at the right speed to go from it's current position to the warp_effect_pos;
		
		// Set ship's velocity to 'speed'
		// This should actually be an AI that flies from the current
		// position through 'shipp->warp_effect_pos' in 'warp_time'
		// and keeps going 
		if ( objp != Player_obj || Player_use_ai )	{
			vec3d vel;
			vel = objp->orient.vec.fvec;
			vm_vec_scale( &vel, warping_speed );
			objp->phys_info.vel = vel;
			objp->phys_info.desired_vel = vel;
			objp->phys_info.prev_ramp_vel.xyz.x = 0.0f;
			objp->phys_info.prev_ramp_vel.xyz.y = 0.0f;
			objp->phys_info.prev_ramp_vel.xyz.z = warping_speed;
			objp->phys_info.linear_thrust.xyz.z = 1.0f;		// How much the forward thruster is applied.  -1 - 1.
		}
	}

	return 1;
}

int WE_Default::warpFrame(float frametime)
{
	auto objp = &Objects[m_objnum];
	auto shipp = &Ships[m_shipnum];
	const auto params = &(m_visual_alcubierre ? shipfx_departure_warp_params(*shipp) :
		shipfx_runtime_warp_params(m_warp_params_index));

	if (m_direction == WarpDirection::WARP_IN)
	{
		if ((shipp->flags[Ship::Ship_Flags::Arriving_stage_1]) && timestamp_elapsed(stage_time_end))
		{
			// let physics know the ship is going to warp in.
			objp->phys_info.flags |= PF_WARP_IN;

			// done doing stage 1 of warp, so go on to stage 2
			shipp->flags.remove(Ship::Ship_Flags::Arriving_stage_1);
			shipp->flags.set(Ship::Ship_Flags::Arriving_stage_2);
			// if the ship is a dock leader; handle all the dockees
			if (object_is_docked(objp)) {
				Assertion(shipp->flags[Ship::Ship_Flags::Dock_leader], "The docked ship warping in (%s) should only be the dock leader at this point!\n", shipp->ship_name);
				dock_function_info dfi;
				dock_evaluate_all_docked_objects(objp, &dfi, object_remove_arriving_stage1_ndl_flag_helper);
				dock_evaluate_all_docked_objects(objp, &dfi, object_set_arriving_stage2_ndl_flag_helper);
			}
			// Make ship move at velocity so that it moves two radii in warp_time seconds.
			vec3d vel;
			vel = objp->orient.vec.fvec;
			vm_vec_scale( &vel, warping_speed );
			objp->phys_info.vel = vel;
			objp->phys_info.desired_vel = vel;
			objp->phys_info.prev_ramp_vel.xyz.x = 0.0f;
			objp->phys_info.prev_ramp_vel.xyz.y = 0.0f;
			objp->phys_info.prev_ramp_vel.xyz.z = warping_speed;
			objp->phys_info.linear_thrust.xyz.z = 0.0f;		// How much the forward thruster is applied.  -1 - 1.

			stage_time_end = timestamp(fl2i(warping_time*1000.0f));
		}
		else if ( (shipp->flags[Ship::Ship_Flags::Arriving_stage_2]) && timestamp_elapsed(stage_time_end) )
		{
			// done doing stage 2 of warp, so turn off arriving flag
			this->warpEnd();

			// notify physics to slow down
			if (params->supercap_warp_physics) {
				// let physics know this is a special warp in
				objp->phys_info.flags |= PF_SUPERCAP_WARP_IN;
			}
		}
	}
	else if (m_direction == WarpDirection::WARP_OUT)
	{
		vec3d tempv;
		float warp_pos;	// position of warp effect in object's frame of reference

		vm_vec_sub( &tempv, &objp->pos, &pos );
		warp_pos = -vm_vec_dot( &tempv, &fvec );


		// Find the closest point on line from center of wormhole
		vec3d cpos;

		fvi_ray_plane(&cpos, &objp->pos, &fvec, &pos, &fvec, 0.0f );

		if ( objp == Player_obj )	{
			// Code for player warpout frame

			if ( (Player->control_mode==PCM_WARPOUT_STAGE2) && (warp_pos > objp->radius) )	{
				gameseq_post_event( GS_EVENT_PLAYER_WARPOUT_DONE_STAGE2 );
			}

			if ( timestamp_elapsed(total_time_end) ) {

				// Something went wrong... oh well, warp him out anyway.
				if ( Player->control_mode != PCM_WARPOUT_STAGE3 )	{
					mprintf(( "Hmmm... player ship warpout time elapsed, but he wasn't in warp stage 3.\n" ));
				}

				this->warpEnd();
			}

		} else {
			// Code for all non-player ships warpout frame

			bool timed_out = timestamp_elapsed(total_time_end);
			if ( timed_out )	{
				int	delta_ms = timestamp_since(total_time_end);
				if (delta_ms > 1000.0f * frametime ) {
					nprintf(("AI", "Frame %i: Ship %s missed departure cue by %7.3f seconds.\n", Framecount, shipp->ship_name, (float) delta_ms/1000.0f));
				}
			}

			// MWA 10/21/97 -- added shipp->flags[Ship::Ship_Flags::No_departure_warp] part of next if statement.  For ships
			// that don't get a wormhole effect, I wanted to drop into this code immediately.
			if ( (warp_pos > objp->radius)  || (shipp->flags[Ship::Ship_Flags::No_departure_warp]) || timed_out )	{
				if (auto* transit = alcubierre_find(m_visual_transit)) {
					// Release the optical tail from the final ship position, without snapping back to the portal.
					if (auto* bubble = transit->bubble.objp_or_null()) {
						transit->clock = std::max(0.0, transit->tail_cap - fireball_lifeleft(bubble));
					}
					alcubierre_anchor_departure_visual(*transit, *objp);
					transit->visual_departing_ship = object_h();
				}
				this->warpEnd();
			} 
		}
	}

	return 1;
}

int WE_Default::warpShipClip(model_render_params *render_info)
{
	if(!this->isValid())
		return 0;

	if (m_visual_transit >= 0) {
		// Keep stock departure completion, but do not slice the hull at the invisible portal.
		const auto& obj = Objects[m_objnum];
		const auto from_portal = obj.pos - pos;
		const float distance_left = obj.radius + vm_vec_dot(&from_portal, &fvec);
		const float fade_seconds = 0.75f;
		const float fade_distance = std::max(1.0f, warping_speed * fade_seconds);
		const float progress_left = std::clamp(std::min(timestamp_until(total_time_end) / (1000.0f * fade_seconds),
			distance_left / fade_distance), 0.0f, 1.0f);
		if (progress_left < 1.0f) {
			const float opacity = progress_left * progress_left * (3.0f - 2.0f * progress_left);
			const float base = render_info->is_alpha_mult_set() ? render_info->get_alpha_mult() : 1.0f;
			render_info->set_alpha_mult(base * opacity);
		}
		return 1;
	}

	render_info->set_clip_plane(pos, fvec);

	return 1;
}

int WE_Default::warpShipRender()
{
	return 1;
}

int WE_Default::getWarpPosition(vec3d *output) const
{
	if(!this->isValid())
		return 0;

	*output = pos;
	return 1;
}

int WE_Default::getWarpOrientation(matrix* output) const
{
	if (!this->isValid())
		return 0;

	auto objp = &Objects[m_objnum];

	if (this->m_direction == WarpDirection::WARP_IN)
		vm_vector_2_matrix_norm(output, &objp->orient.vec.fvec, nullptr, nullptr);
	else {
		vec3d backwards = objp->orient.vec.fvec;
		vm_vec_negate(&backwards);
		vm_vector_2_matrix_norm(output, &backwards, nullptr, nullptr);
	}
    return 1;
}

float shipfx_calculate_arrival_warp_distance(object *objp)
{
	Assertion(objp != nullptr && objp->type == OBJ_SHIP, "Object parameter to shipfx_calculate_arrival_warp_distance must be a ship!");
	auto shipp = &Ships[objp->instance];

	// c.f. WE_Default::warpStart()
	float half_length, warping_dist;
	if (object_is_docked(objp))
	{
		half_length = dock_calc_max_semilatus_rectum_parallel_to_axis(objp, Z_AXIS);
		warping_dist = 2.0f * half_length;
	}
	else
	{
		warping_dist = ship_class_get_length(&Ship_info[shipp->ship_info_index]);
		half_length = 0.5f * warping_dist;
	}
	float warping_time = shipfx_calculate_warp_time(objp, WarpDirection::WARP_IN, half_length, warping_dist);
	float warping_speed = warping_dist / warping_time;

	auto warpin_params = &Warp_params[shipp->warpin_params_index];

	// the total distance is a full length from its current position, plus the distance it takes to slow down from its warping speed
	float decel_time_const = objp->phys_info.forward_decel_time_const;
	if (warpin_params->supercap_warp_physics) {
		// super cap style warpins are annoying, one time constant while above their max speed, a different one while slowing down from there
		float supercap_slowdown_dist = (warping_speed - (objp->phys_info.max_vel.xyz.z + SUPERCAP_WARP_EXCESS_SPD_THRESHOLD)) * SUPERCAP_WARP_T_CONST;
		float regular_slowdown_dist = (objp->phys_info.max_vel.xyz.z + SUPERCAP_WARP_EXCESS_SPD_THRESHOLD) * decel_time_const;

		return warping_dist + supercap_slowdown_dist + regular_slowdown_dist;
	} else {
		return warping_dist + warping_speed * decel_time_const;
	}
}

//********************-----CLASS: WE_BSG-----********************//
WE_BSG::WE_BSG(int objnum, WarpDirection direction)
	: WarpEffect(objnum, direction)
{
	//Zero animation and such
	anim = shockwave = -1;
	anim_fps = shockwave_fps = 0;
	anim_nframes = shockwave_nframes = 0;
	anim_total_time = shockwave_total_time = 0;

	if (!isValid())
		return;
	auto objp = &Objects[m_objnum];
	auto sip = &Ship_info[m_ship_info_index];
	const auto params = &Warp_params[m_warp_params_index];

	//Setup anim name
	char tmp_name[MAX_FILENAME_LEN];
	memset(tmp_name, 0, MAX_FILENAME_LEN);
	strcpy_s(tmp_name, params->anim);
	strlwr(tmp_name);

	if(strlen(tmp_name))
	{
		//Load anim
		anim = bm_load_either(tmp_name, &anim_nframes, &anim_fps, NULL, true);
		if(anim > -1)
		{
			anim_total_time = fl2i(((float)anim_nframes / (float)anim_fps) * 1000.0f);
		}

		//Setup shockwave name
		strncat(tmp_name, "-shockwave", MAX_FILENAME_LEN-1);

		//Load shockwave
		shockwave = bm_load_either(tmp_name, &shockwave_nframes, &shockwave_fps, NULL, true);
		if(shockwave > -1)
		{
			shockwave_total_time = fl2i(((float)shockwave_nframes / (float)shockwave_fps) * 1000.0f);
		}
	}
	//Set radius
	tube_radius = 0.0f;
	shockwave_radius = 0.0f;

	//Use the warp radius for shockwave radius, not tube radius
	shockwave_radius = params->radius;

	polymodel *pm = model_get(sip->model_num);
	if(pm == NULL)
	{
		autocenter = vmd_zero_vector;
		z_offset_max = objp->radius;
		z_offset_min = -objp->radius;

		if(tube_radius <= 0.0f)
			tube_radius = objp->radius;

		if(shockwave_radius <= 0.0f)
			shockwave_radius = objp->radius;	
	}
	else
	{
		//Autogenerate everything from ship dimensions
		if(tube_radius <= 0.0f)
			tube_radius = MAX((pm->maxs.xyz.y - pm->mins.xyz.y), (pm->maxs.xyz.x - pm->mins.xyz.x))/2.0f;
		autocenter = pm->autocenter;
		z_offset_max = pm->maxs.xyz.z - pm->autocenter.xyz.z;
		z_offset_min = pm->mins.xyz.z - pm->autocenter.xyz.z;

		if (shockwave_radius <= 0.0f)
			shockwave_radius = z_offset_max - z_offset_min;
	}

	//*****Timing
	stage = -1;

	stage_duration[0] = params->time;
	stage_duration[1] = MAX(anim_total_time - params->time, shockwave_total_time);

	stage_time_start = stage_time_end = total_time_start = total_time_end = timestamp();

	//*****Sound
	snd_range_factor = 1.0f;
	snd_start = snd_end = sound_handle::invalid();
	snd_start_gs = snd_end_gs = NULL;

	//*****Instance
	pos = vmd_zero_vector;
}

WE_BSG::~WE_BSG()
{
	if(anim > -1)
		bm_unload(anim);
	if(shockwave > -1)
		bm_unload(shockwave);
}

void WE_BSG::pageIn()
{
	if(anim > -1)
		bm_page_in_texture(anim);
	if(shockwave > -1)
		bm_page_in_texture(shockwave);
}

int WE_BSG::warpStart()
{
	if(!WarpEffect::warpStart())
		return 0;

	//WMC - bail
	if (anim < 0 && shockwave < 0)
	{
		this->warpEnd();
		return 0;
	}

	auto objp = &Objects[m_objnum];
	auto shipp = &Ships[m_shipnum];
	const auto params = &Warp_params[m_warp_params_index];

	//WMC - If object is docked now, update data:
	if(object_is_docked(objp))
	{
		z_offset_max = dock_calc_max_semilatus_rectum_parallel_to_axis(objp, Z_AXIS);
		z_offset_min = -z_offset_max;
		if(tube_radius <= 0.0f)
		{
			float x_radius = dock_calc_max_semilatus_rectum_parallel_to_axis(objp, X_AXIS);
			float y_radius = dock_calc_max_semilatus_rectum_parallel_to_axis(objp, Y_AXIS);
			tube_radius = MAX(x_radius, y_radius);
		}

		shockwave_radius = z_offset_max - z_offset_min;

		dock_calc_docked_actual_center(&autocenter, objp);
	}

	if (m_direction == WarpDirection::WARP_IN)
	{
		shipp->flags.set(Ship::Ship_Flags::Arriving_stage_1);
		// dock leader needs to handle dockees
		if (object_is_docked(objp)) {
			Assertion(shipp->flags[Ship::Ship_Flags::Dock_leader], "The ship warping in (%s) must be the dock leader at this point!\n", shipp->ship_name);
			dock_function_info dfi;
			dock_evaluate_all_docked_objects(objp, &dfi, object_set_arriving_stage1_ndl_flag_helper);
		}
	}
	else
        shipp->flags.set(Ship::Ship_Flags::Depart_warp);

	//*****Sound
	if(params->snd_start.isValid())
	{
		snd_start_gs = gamesnd_get_game_sound(params->snd_start);
		snd_start = snd_play_3d(snd_start_gs, &objp->pos, &View_position, 0.0f, NULL, 0, 1, SND_PRIORITY_SINGLE_INSTANCE, NULL, snd_range_factor);
	}
	if(params->snd_end.isValid())
	{
		snd_end_gs = gamesnd_get_game_sound(params->snd_end);
		snd_end    = sound_handle::invalid();
	}

	stage = 0;
	int total_duration = 0;
	for(int i = 0; i < WE_BSG_NUM_STAGES; i++)
		total_duration += stage_duration[i];

	total_time_start = timestamp();
	total_time_end = timestamp(total_duration);

	stage_time_start = total_time_start;
	stage_time_end = timestamp(stage_duration[stage]);

	return 1;
}

int WE_BSG::warpFrame(float  /*frametime*/)
{
	if(!this->isValid())
		return 0;

	auto objp = &Objects[m_objnum];
	auto shipp = &Ships[m_shipnum];

	while( timestamp_elapsed(stage_time_end ))
	{
		stage++;
		if(stage < WE_BSG_NUM_STAGES)
		{
			stage_time_start = timestamp();
			stage_time_end = timestamp(stage_duration[stage]);
		}
		switch(stage)
		{
			case 1:
				if (m_direction == WarpDirection::WARP_IN)
				{
					shipp->flags.remove(Ship::Ship_Flags::Arriving_stage_1);
					shipp->flags.set(Ship::Ship_Flags::Arriving_stage_2);
					// dock leader needs to handle dockees
					if (object_is_docked(objp)) {
						Assertion(shipp->flags[Ship::Ship_Flags::Dock_leader], "The ship warping in (%s) must be the dock leader at this point!\n", shipp->ship_name);
						dock_function_info dfi;
						dock_evaluate_all_docked_objects(objp, &dfi, object_remove_arriving_stage1_ndl_flag_helper);
						dock_evaluate_all_docked_objects(objp, &dfi, object_set_arriving_stage2_ndl_flag_helper);
					}
				}
				break;
			default:
				this->warpEnd();
				return 0;
		}
	}

	switch(stage)
	{
		case 0:
		case 1:
			vm_vec_unrotate(&pos, &autocenter, &objp->orient);
			vm_vec_add2(&pos, &objp->pos);
			break;
		default:
			this->warpEnd();
			return 0;
	}

	if (snd_start.isValid())
		snd_update_3d_pos(snd_start, snd_start_gs, &objp->pos, 0.0f, snd_range_factor);

	return 1;
}

int WE_BSG::warpShipClip(model_render_params *render_info)
{
	if(!this->isValid())
		return 0;

	auto objp = &Objects[m_objnum];

	if (m_direction == WarpDirection::WARP_OUT && stage > 0)
	{
		vec3d position;
		vm_vec_scale_add(&position, &objp->pos, &objp->orient.vec.fvec, objp->radius);

		render_info->set_clip_plane(position, objp->orient.vec.fvec);
	}

	return 1;
}

int WE_BSG::warpShipRender()
{
	if(!this->isValid())
		return 0;

	if(anim < 0 && shockwave < 0)
		return 0;

	auto objp = &Objects[m_objnum];

	// SUSHI: Turning off Zbuffering results in the FTL effect showing up through ship hulls. 
	// The effect is slightly degraded by leaving it on, but ATM it's worth the tradeoff.
	// turn off zbuffering	
	//int saved_zbuffer_mode = gr_zbuffer_get();
	//gr_zbuffer_set(GR_ZBUFF_NONE);

	if(anim > -1)
	{
		//Figure out which frame we're on
		int anim_frame = fl2i( ((float)(timestamp() - total_time_start)/1000.0f) * (float)anim_fps);

		if ( anim_frame < anim_nframes )
		{
			//Set the correct frame
			//gr_set_bitmap(anim + anim_frame, GR_ALPHABLEND_FILTER, GR_BITBLT_MODE_NORMAL, 1.0f);		

			//Do warpout geometry
			vec3d start, end;
			vm_vec_scale_add(&start, &pos, &objp->orient.vec.fvec, z_offset_min);
			vm_vec_scale_add(&end, &pos, &objp->orient.vec.fvec, z_offset_max);

			//Render the warpout effect
			//batch_add_beam(anim + anim_frame, TMAP_FLAG_GOURAUD | TMAP_FLAG_RGB | TMAP_FLAG_TEXTURED | TMAP_FLAG_CORRECT | TMAP_HTL_3D_UNLIT, &start, &end, tube_radius*2.0f, 1.0f);
			batching_add_beam(anim + anim_frame, &start, &end, tube_radius * 2.0f, 1.0f);
		}
	}

	if(stage == 1 && shockwave > -1)
	{
		int shockwave_frame = fl2i( ((float)(timestamp() - stage_time_start)/1000.0f) * (float)shockwave_fps);

		if(shockwave_frame < shockwave_nframes)
		{
			vertex p;
            
            memset(&p, 0, sizeof(p));
            
			g3_transfer_vertex(&p, &pos);

			batching_add_volume_bitmap(shockwave + shockwave_frame, &p, 0, shockwave_radius, 1.0f);
		}
	}

	// restore zbuffer mode
	//gr_zbuffer_set(saved_zbuffer_mode);
	return 1;
}

int WE_BSG::warpEnd()
{
	if (snd_start.isValid())
		snd_stop(snd_start);
	if (snd_end_gs != nullptr && m_objnum >= 0)
		snd_end = snd_play_3d(snd_end_gs, &Objects[m_objnum].pos, &View_position, 0.0f, nullptr, 0, 1.0f, SND_PRIORITY_SINGLE_INSTANCE, nullptr, snd_range_factor);

	return WarpEffect::warpEnd();
}

//WMC - These two functions are used to fool collision detection code
//And do player warpout
int WE_BSG::getWarpPosition(vec3d *output) const
{
	if (!this->isValid())
		return 0;

	auto objp = &Objects[m_objnum];

	vec3d position;
	vm_vec_scale_add(&position, &objp->pos, &objp->orient.vec.fvec, objp->radius);

	*output = position;
	return 1;
}

int WE_BSG::getWarpOrientation(matrix* output) const
{
	if (!this->isValid())
		return 0;

	auto objp = &Objects[m_objnum];

	vm_vector_2_matrix_norm(output, &objp->orient.vec.fvec, nullptr, nullptr);
	return 1;
}

//********************-----CLASS: WE_Homeworld-----********************//
const float HOMEWORLD_SWEEPER_LINE_THICKNESS = 0.002f; // How tall the initial and final hyperspace "lines" are, as a factor of height
WE_Homeworld::WE_Homeworld(int objnum, WarpDirection direction)
	: WarpEffect(objnum, direction)
{
	if(!this->isValid())
		return;

	auto objp = &Objects[m_objnum];
	auto sip = &Ship_info[m_ship_info_index];
	const auto params = &Warp_params[m_warp_params_index];

	//Stage and time
	stage = 0;
	stage_time_start = stage_time_end = timestamp();

	//Stage duration presets
	stage_duration[0] = 0;
	stage_duration[1] = 1200;
	stage_duration[2] = 1600;
	stage_duration[3] = -1;
	stage_duration[4] = 1600;
	stage_duration[5] = 1200;

	//Configure stage duration 3
	stage_duration[3] = params->time - (stage_duration[1] + stage_duration[2] + stage_duration[4] + stage_duration[5]);
	if (stage_duration[3] <= 0)
		stage_duration[3] = 3400; // set for a 9 second total time

	//Anim
	anim = bm_load_either(params->anim, &anim_nframes, &anim_fps, nullptr, true);

	pos = vmd_zero_vector;
	fvec = vmd_zero_vector;

	polymodel *pm = model_get(sip->model_num);
	width_full = params->radius;
	if(pm != nullptr)
	{
		if(width_full <= 0.0f)
		{
			width_full = pm->maxs.xyz.x - pm->mins.xyz.x;
			height_full = pm->maxs.xyz.y - pm->mins.xyz.y;
			z_offset_max = pm->maxs.xyz.z;
			z_offset_min = pm->mins.xyz.z;
		}
	}
	else
	{
		if(width_full <= 0.0f)
		{
			width_full = 2.0f*objp->radius;
		}
		height_full = width_full;
		z_offset_max = objp->radius;
		z_offset_min = -objp->radius;
	}
	//WMC - This scales up or down the sound depending on ship size, with ~100m diameter ship as base
	//REMEMBER: Radius != diameter
	snd_range_factor = sqrt(width_full*width_full+height_full*height_full)/141.421356f;

	if(width_full <= 0.0f)
		width_full = 1.0f;
	if(height_full <= 0.0f)
		height_full = 1.0f;
	width = width_full;
	height = 0.0f;

	//Sound
	snd    = sound_handle::invalid();
	snd_gs = NULL;
}

WE_Homeworld::~WE_Homeworld()
{
	if(anim > -1)
		bm_unload(anim);
}

int WE_Homeworld::warpStart()
{
	if(!this->isValid())
		return 0;

	if(anim < 0)
	{
		this->warpEnd();
		return 0;
	}

	auto objp = &Objects[m_objnum];
	auto shipp = &Ships[m_shipnum];
	const auto params = &Warp_params[m_warp_params_index];
	
	stage = 1;
	total_time_start = timestamp();
	total_time_end = 0;
	for(int i = 0; i < WE_HOMEWORLD_NUM_STAGES; i++)
	{
		total_time_end += stage_duration[i];
	}
	stage_time_start = total_time_start;
	stage_time_end = timestamp(stage_duration[stage]);

	//Position
	vm_vec_scale_add(&pos, &objp->pos, &objp->orient.vec.fvec, z_offset_max);
	fvec = objp->orient.vec.fvec;
	if (m_direction == WarpDirection::WARP_OUT)
		vm_vec_negate(&fvec);

	width = 0.f;
	height = height_full * HOMEWORLD_SWEEPER_LINE_THICKNESS;

	if (m_direction == WarpDirection::WARP_IN)
	{
		shipp->flags.set(Ship::Ship_Flags::Arriving_stage_1);
		// dock leader needs to handle dockees
		if (object_is_docked(objp)) {
			Assertion(shipp->flags[Ship::Ship_Flags::Dock_leader], "The ship warping in (%s) must be the dock leader at this point!\n", shipp->ship_name);
			dock_function_info dfi;
			dock_evaluate_all_docked_objects(objp, &dfi, object_set_arriving_stage1_ndl_flag_helper);
		}
	}
	else if (m_direction == WarpDirection::WARP_OUT)
	{
        shipp->flags.set(Ship::Ship_Flags::Depart_warp);
	}
	else
	{
		this->warpEnd();
		return 0;
	}

	if(params->snd_start.isValid())
	{
		snd_gs = gamesnd_get_game_sound(params->snd_start);
		snd = snd_play_3d(snd_gs, &pos, &View_position, 0.0f, NULL, 0, 1, SND_PRIORITY_SINGLE_INSTANCE, NULL, snd_range_factor);
	}

	return 1;
}

int WE_Homeworld::warpFrame(float  /*frametime*/)
{
	if(!this->isValid())
		return 0;

	auto objp = &Objects[m_objnum];
	auto shipp = &Ships[m_shipnum];

	//Setup stage
	while( timestamp_elapsed(stage_time_end ))
	{
		stage++;
		if(stage < WE_HOMEWORLD_NUM_STAGES)
		{
			stage_time_start = timestamp();
			stage_time_end = timestamp(stage_duration[stage]);
		}
		switch(stage)
		{
			case 2:
				break;
			case 3:
				if (m_direction == WarpDirection::WARP_IN)
				{
					objp->phys_info.flags |= PF_WARP_IN;
					shipp->flags.remove(Ship::Ship_Flags::Arriving_stage_1);
					shipp->flags.set(Ship::Ship_Flags::Arriving_stage_2);
					// dock leader needs to handle dockees
					if (object_is_docked(objp)) {
						Assertion(shipp->flags[Ship::Ship_Flags::Dock_leader], "The ship warping in (%s) must be the dock leader at this point!\n", shipp->ship_name);
						dock_function_info dfi;
						dock_evaluate_all_docked_objects(objp, &dfi, object_remove_arriving_stage1_ndl_flag_helper);
						dock_evaluate_all_docked_objects(objp, &dfi, object_set_arriving_stage2_ndl_flag_helper);
					}
				}

				break;
			case 4:
				break;
			case 5:
				break;
			default:
				this->warpEnd();
				return 0;
		}
	}

	//Process stage
	float sweeper_z_position;

	float progress = ((float)timestamp() - (float)stage_time_start) / ((float)stage_time_end - (float)stage_time_start);
	float adjusted_progress = progress * 1.2f - 0.1f;    // we'll let the progress "overflow" a bit and then clamp it, so the sweeper
	CLAMP(adjusted_progress, 0.f, 1.f);                  // lingers for a moment at the beginning and end of the grow and shrink stages
	float visual_progress = ((3.f - 2 * adjusted_progress) * adjusted_progress * adjusted_progress); // good ol' cubic easing function

	switch(stage)
	{
		case 1:
			sweeper_z_position = z_offset_max;
			width = width_full * visual_progress;
			break;
		case 2:
			sweeper_z_position = z_offset_max;
			height = (height_full * visual_progress) + height_full * HOMEWORLD_SWEEPER_LINE_THICKNESS;
			break;
		case 3:
			sweeper_z_position = z_offset_max - adjusted_progress * (z_offset_max - z_offset_min);
			break;
		case 4:
			sweeper_z_position = z_offset_min;
			height = (height_full * (1.f - visual_progress)) + height_full * HOMEWORLD_SWEEPER_LINE_THICKNESS;
			break;
		case 5:
			sweeper_z_position = z_offset_min;
			width = width_full * (1.f - visual_progress);
			break;
		default:
			this->warpEnd();
			return 0;
	}

	//update sweeper position
	vm_vec_scale_add(&pos, &objp->pos, &objp->orient.vec.fvec, sweeper_z_position);

	//Update sound
	if (snd.isValid())
		snd_update_3d_pos(snd, snd_gs, &pos, 0.0f, snd_range_factor);
		
	return 1;
}

int WE_Homeworld::warpShipClip(model_render_params *render_info)
{
	if(!this->isValid())
		return 0;

	render_info->set_clip_plane(pos, fvec);
	return 1;
}

int WE_Homeworld::warpShipRender()
{
	if(!this->isValid())
		return 0;

	int frame = 0;
	if(anim_fps > 0)
		frame = fl2i( (int)(((float)(timestamp() - (float)total_time_start)/1000.0f) * (float)anim_fps) % anim_nframes);

	//Set the correct frame
	batching_add_polygon(anim + frame, &pos, &Objects[m_objnum].orient, width, height);

	return 1;
}

int WE_Homeworld::warpEnd()
{
	if (snd.isValid())
		snd_stop(snd);
	return WarpEffect::warpEnd();
}

int WE_Homeworld::getWarpPosition(vec3d *output) const
{
	if(!this->isValid())
		return 0;

	*output = pos;
	return 1;
}

int WE_Homeworld::getWarpOrientation(matrix* output) const
{
	if (!this->isValid())
		return 0;

	auto objp = &Objects[m_objnum];

	if (this->m_direction == WarpDirection::WARP_IN)
		*output = objp->orient;
	else {
		vec3d backwards = objp->orient.vec.fvec;
		vm_vec_negate(&backwards);
		vm_vector_2_matrix_norm(output, &backwards, &objp->orient.vec.uvec, nullptr);
	}

	return 1;
}

//********************-----CLASS: WE_Hyperspace----********************//
WE_Hyperspace::WE_Hyperspace(int objnum, WarpDirection direction)
	: WarpEffect(objnum, direction)
{
	if (!isValid())
		return;
	auto objp = &Objects[m_objnum];
	const auto params = &Warp_params[m_warp_params_index];

	total_duration = params->time;
	if (total_duration <= 0)
		total_duration = 1000;

	accel_or_decel_exp = params->accel_exp;

	total_time_start = total_time_end = timestamp();
	pos_final = vmd_zero_vector;
	scale_factor = 750.0f * objp->radius;
	
	initial_velocity = 1.0f;
	
	//*****Sound
	snd_range_factor = 1.0f * objp->radius;
	snd_start = snd_end = sound_handle::invalid();
	snd_start_gs = snd_end_gs = nullptr;
}

int WE_Hyperspace::warpStart()
{
	if(!this->isValid())
		return 0;

	auto objp = &Objects[m_objnum];
	auto shipp = &Ships[m_shipnum];
	auto sip = &Ship_info[m_ship_info_index];
	const auto params = &Warp_params[m_warp_params_index];

	total_time_start = timestamp();
	total_time_end = timestamp(total_duration);
	
	if (m_direction == WarpDirection::WARP_IN)
	{
		auto ship_entry = ship_registry_get(shipp->ship_name);
		if (ship_entry && ship_entry->has_p_objp()) {
			initial_velocity = ship_entry->p_objp()->initial_velocity * sip->max_speed / 100.0f;
		}

		shipp->flags.set(Ship::Ship_Flags::Arriving_stage_1);
		// dock leader needs to handle dockees
		if (object_is_docked(objp)) {
			Assertion(shipp->flags[Ship::Ship_Flags::Dock_leader], "The ship warping in (%s) must be the dock leader at this point!\n", shipp->ship_name);
			dock_function_info dfi;
			dock_evaluate_all_docked_objects(objp, &dfi, object_set_arriving_stage1_ndl_flag_helper);
			// docked objects use speed to find the object that controls movement; therefore the warping in dock leader must have the highest speed!
			objp->phys_info.speed = (scale_factor / params->time)*1000.0f;
		}
		objp->phys_info.flags |= PF_WARP_IN;
		objp->flags.remove(Object::Object_Flags::Physics);
	}
	else if (m_direction == WarpDirection::WARP_OUT)
	{
		// wookieejedi - if the ship is already in the mission the initial_velocity for warpout should be the ship's current speed
		initial_velocity = objp->phys_info.fspeed;
		shipp->flags.set(Ship::Ship_Flags::Depart_warp);
	}
	else
	{
		this->warpEnd();
	}

	pos_final = objp->pos;
	
	// Cyborg17 - After setting pos_final, we should move the ship to the actual starting position.
	vm_vec_scale_add(&objp->pos, &pos_final, &objp->orient.vec.fvec, -scale_factor);

	if (params->snd_start.isValid())
	{
		snd_start_gs = gamesnd_get_game_sound(params->snd_start);
		snd_start = snd_play_3d(snd_start_gs, &pos_final, &View_position, 0.0f, nullptr, 0, 1, SND_PRIORITY_SINGLE_INSTANCE, nullptr, snd_range_factor);
	}
	if (params->snd_end.isValid())
	{
		snd_end_gs = gamesnd_get_game_sound(params->snd_end);
		snd_end    = sound_handle::invalid();
	}
	
	return 1;
}

int WE_Hyperspace::warpFrame(float  /*frametime*/)
{
	if(!this->isValid())
		return 0;

	auto objp = &Objects[m_objnum];

	if(timestamp_elapsed(total_time_end))
	{
		objp->pos = pos_final;
        objp->flags.set(Object::Object_Flags::Physics);
		this->warpEnd();
	}
	else
	{
		// How far along in the effect we are, in range of 0.0..1.0.
		float progress = ((float)timestamp() - (float)total_time_start)/(float)total_duration;
		float scale = 0.0f;
		if (m_direction == WarpDirection::WARP_IN)
		{
			scale = scale_factor*(1.0f-pow((1.0f-progress), accel_or_decel_exp))-scale_factor;

			// Makes sure that the velocity won't drop below the ship's initial
			// velocity during the warpin. Ideally it should be done more
			// smoothly than this.
			scale = MIN(scale, (initial_velocity * (total_duration / 1000) * -(1.0f - progress)));
		}
		else
		{
			scale = scale_factor*pow(progress, accel_or_decel_exp);

			// Makes sure the warpout velocity won't drop below the ship's last
			// known real velocity.
			scale += initial_velocity * (total_duration / 1000) * progress;
		}
		vm_vec_scale_add(&objp->pos, &pos_final, &objp->orient.vec.fvec, scale);
	}
	
	if (snd_start.isValid())
		snd_update_3d_pos(snd_start, snd_start_gs, &pos_final, 0.0f, snd_range_factor);
	
	return 1;
}
int WE_Hyperspace::warpEnd()
{
	if (snd_start.isValid())
		snd_stop(snd_start);
	if(snd_end_gs != nullptr && m_objnum >= 0)
		snd_end = snd_play_3d(snd_end_gs, &Objects[m_objnum].pos, &View_position, 0.0f, nullptr, 0, 1.0f, SND_PRIORITY_SINGLE_INSTANCE, nullptr, snd_range_factor);

	return WarpEffect::warpEnd();
}
