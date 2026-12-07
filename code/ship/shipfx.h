/*
 * Copyright (C) Volition, Inc. 1999.  All rights reserved.
 *
 * All source code herein is the property of Volition, Inc. You may not sell 
 * or otherwise commercially exploit the source or things you created based on the 
 * source.
 *
*/



#ifndef _SHIPFX_H
#define _SHIPFX_H

#include "globalincs/pstypes.h"
#include "graphics/grbatch.h"
#include "model/modelrender.h"
#include "ship/alcubierre_render.h"

class object;
class ship;
class ship_info;
struct game_snd;
class ship_subsys;
struct shockwave_create_info;
struct vec3d;
struct matrix;

// Make sparks fly off of ship n
// sn = spark number to spark, corrosponding to element in
//      ship->hitpos array.  If this isn't -1, it is a just
//      got hit by weapon spark, otherwise pick one randomally.
void shipfx_emit_spark( int n, int sn );

// Does the special effects to blow a subsystem off a ship
extern void shipfx_blow_off_subsystem(object *ship_obj, ship *ship_p, const ship_subsys *subsys, const vec3d *exp_center, bool no_explosion = false, bool no_fireballs = false);

// Creates "ndebris" pieces of debris on random verts of the "submodel" in the 
// ship's model.
extern void shipfx_blow_up_model(object *obj, int submodel, int ndebris, const vec3d *exp_center, const ship_subsys *subsys = nullptr);


// =================================================
//          SHIP WARP IN EFFECT STUFF
// =================================================

// if we are specifying a Default warp with an index into fireball.tbl, use this flag
#define WT_DEFAULT_WITH_FIREBALL	(1<<31)

// if we have more than one flag defined above, this should mask all of them
#define WT_FLAG_MASK				~(1<<31)

// Warp type defines
#define WT_DEFAULT					0
#define WT_KNOSSOS					1
#define WT_DEFAULT_THEN_KNOSSOS		2
#define WT_IN_PLACE_ANIM			3
#define WT_SWEEPER					4
#define WT_HYPERSPACE				5
#define WT_ALCUBIERRE				6

extern const char *Warp_types[];
extern int Num_warp_types;
extern int warptype_match(const char *p);

extern void ship_set_warp_effects(object *objp);
// Settle any active warp affected by the replacement before rebuilding the ship model and physics.
extern void shipfx_prepare_warp_replacement(object* objp, int warpin_params_index, int warpout_params_index);

enum class WarpDirection { NONE, WARP_IN, WARP_OUT };


// When a ship warps in, this gets called to start the effect
extern void shipfx_warpin_start( object *objp );

// During a ship warp in, this gets called each frame to move the ship
extern void shipfx_warpin_frame( object *objp, float frametime );

// ScriptHandled means a Lua override owns the departure, not that the native effect refused to start.
enum class WarpoutStartResult { Started, ScriptHandled, Rejected };
WarpoutStartResult shipfx_warpout_start(object* objp);

// During a ship warp out, this gets called each frame to move the ship
extern void shipfx_warpout_frame( object *objp, float frametime );
void shipfx_abort_warpout(object* objp);
// True while this object belongs to a live Alcubierre docking assembly.
bool shipfx_alcubierre_owns_dock_member(const object* objp);

// True while the ship's own Alcubierre departure is still charging: the field has not started to carry it, so the
// departure can be cancelled.
bool shipfx_alcubierre_warpout_active(const object* objp);
bool shipfx_alcubierre_charging(const object* objp);
void shipfx_alcubierre_reset();
void shipfx_alcubierre_process(float frametime);
void shipfx_alcubierre_process_tide(float frametime);
bool shipfx_alcubierre_prepare_collisions();
bool shipfx_alcubierre_solid_contact(const object* member);
// Fraction of the current simulation step covered by the member's swept hull.
float shipfx_alcubierre_collision_prefix(const object* member);
bool shipfx_alcubierre_buffer_precedes_contact(const object* member, float hit_time, bool frame_time = false);
void shipfx_alcubierre_sync_solid_contacts();
void shipfx_alcubierre_record_solid_collision(const object* member, float hit_time, bool frame_time = false);
void shipfx_alcubierre_finish_collisions();

// Static metric buffer (tools/alcubierre/MODEL.md section 13). All of these do nothing in multiplayer.
// True while the ship is braced or locked out after an overload: it must not warp.
bool shipfx_alcubierre_buffer_blocks_warp(const ship* shipp);
// Braces the ship's buffer now (player control, sexp). Returns false when the ship cannot brace: no buffer block, no
// engine subsystem, engines out, own transit, lockout, cooldown, a wall that was on the hull when the last brace ended
// still on it, or already braced.
bool shipfx_alcubierre_buffer_brace(object* objp);
// Ends the brace. `punish` true is the end of a brace that ran its course (an overload locks the buffer and warp out, and the
// cooldown applies); false is the ship's own release (sexp), with neither.
void shipfx_alcubierre_buffer_release(object* objp, bool punish = true);
// The ship starts a warp of its own: its brace ends at once (the ship becomes a member of its own transit).
void shipfx_alcubierre_buffer_own_warp(object* objp);
// Sets whether the ship braces by itself when a transit's wall is predicted to reach its hull.
void shipfx_alcubierre_buffer_set_auto(object* objp, bool enable);

// What the buffer gauge of the HUD shows (MODEL.md section 13.3).
enum class AlcubierreBufferHudState { Ready, Braced, Cooldown, Lockout, Offline };
struct AlcubierreBufferHud {
	AlcubierreBufferHudState state = AlcubierreBufferHudState::Ready;
	float demand = 0.0f;       // demand of the last frame at full strength
	float capacity = 0.0f;
	float strength = 1.0f;     // s
	float time_left = 0.0f;    // seconds of the lockout or the cooldown
};
// False when the ship has no buffer (the gauge shows nothing).
bool shipfx_alcubierre_buffer_hud(const ship* shipp, AlcubierreBufferHud& out);


// =================================================
//				WARP PARAMS
// =================================================

// WarpParams allows per-ship customization of what was previously in ships.tbl
class WarpParams
{
public:
	WarpDirection	direction = WarpDirection::WARP_IN;

	char		anim[MAX_FILENAME_LEN];
	float		radius = 0.0f;
	gamesnd_id	snd_start;
	gamesnd_id	snd_end;
	float		speed = 0.0f;
	int			time = 0;					// in ms
	float		accel_exp = 1.0f;
	int			warp_type = WT_DEFAULT;
	bool		supercap_warp_physics = false;

	// only valid for warpout
	int			warpout_engage_time = -1;	// in ms
	float		warpout_player_speed = 0.0f;

	WarpParams();
	bool operator==(const WarpParams &other);
	bool operator!=(const WarpParams &other);
};

extern SCP_vector<WarpParams> Warp_params;
// Runtime view: native authoring parameters are retained in the tables and in
// FRED, but multiplayer's conventional fallback uses conventional defaults.
const WarpParams& shipfx_runtime_warp_params(const WarpParams& authored, bool multiplayer);
const WarpParams& shipfx_runtime_warp_params(int params_index);
const WarpParams& shipfx_departure_warp_params(const ship& shipp);
inline bool shipfx_use_visual_departure(bool from_cue, bool multiplayer, bool player, bool explicit_native,
	bool inherited_or_unchanged, int warp_type)
{
	return from_cue && !multiplayer && !player && !explicit_native && inherited_or_unchanged &&
		warp_type == WT_ALCUBIERRE;
}

extern int find_or_add_warp_params(const WarpParams &params);
int parse_warp_params(const WarpParams* inherit_from, WarpDirection direction, const char* info_type_name,
	const char* info_name, bool set_supercap_warp_physics = false, bool* explicit_native_type = nullptr);

extern float shipfx_calculate_warp_time(object *objp, WarpDirection warp_dir, float half_length, float warping_dist);
extern float shipfx_calculate_arrival_warp_distance(object *objp);

// =================================================
//          SHIP SHADOW EFFECT STUFF
// =================================================

// Given world point see if it is in a shadow.
bool shipfx_eye_in_shadow( vec3d *eye_pos, object *src_obj, int light_n);


// =================================================
//          SHIP GUN FLASH EFFECT STUFF
// =================================================

// Resets the ship flash stuff. Call before
// each level.
void shipfx_flash_init();

// Given that a ship fired a weapon, light up the model
// accordingly.
// Set is_primary to non-zero if this is a primary weapon.
// Gun_pos should be in object's frame of reference, not world!!!
void shipfx_flash_create(object *objp, int model_num, vec3d *gun_pos, vec3d *gun_dir, int is_primary, int weapon_info_index, int weapon_objnum);

// Does whatever processing needs to be done each frame.
void shipfx_flash_do_frame(float frametime);


// =================================================
//          LARGE SHIP EXPLOSION EFFECT STUFF
// =================================================

// Call between levels
void shipfx_large_blowup_level_init();

// Returns 0 if couldn't init
void shipfx_large_blowup_init(ship *shipp);

// Returns 1 when explosion is done
int shipfx_large_blowup_do_frame(ship *shipp, float frametime);

void shipfx_large_blowup_queue_render(model_draw_list *scene, ship* shipp);

void shipfx_debris_limit_speed(const struct debris *db, const ship *shipp);

// sound manager fore big ship sub explosions sounds
void do_sub_expl_sound(float radius, vec3d* sound_pos, sound_handle* sound_handle);

// do all shockwaves for a ship blowing up
void shipfx_do_shockwave_stuff(ship *shipp, shockwave_create_info *sci);


// =================================================
//          ELECTRICAL SPARKS ON DAMAGED SHIPS EFFECT STUFF
// =================================================
void shipfx_do_lightning_arcs_frame( ship *shipp );


// =================================================
//				NEBULA LIGHTNING
// =================================================
void shipfx_do_lightning_frame( ship *shipp );


// engine wash level init
void shipfx_engine_wash_level_init();

// pause engine wash sounds
void shipfx_stop_engine_wash_sound();


//********************-----CLASS: WarpEffect-----********************//
class WarpEffect
{
protected:
	//core variables
	int m_objnum = -1;
	WarpDirection m_direction = WarpDirection::NONE;

	//variables provided for expediency
	int m_shipnum = -1;
	int m_ship_info_index = -1;
	int m_warp_params_index = -1;

public:
	WarpEffect() = default;
	explicit WarpEffect(int objnum, WarpDirection direction);
	virtual ~WarpEffect() = default;

	bool isValid() const;

	virtual void pageIn();
	virtual void pageOut();

	virtual int warpStart();
	virtual int warpFrame(float frametime);
	virtual int warpShipClip(model_render_params *render_info);
	virtual int warpShipRender();
	virtual int warpEnd();
	virtual void warpAbort() {}
	virtual bool isAlcubierre() const { return false; }
	virtual bool isVisualAlcubierre() const { return false; }
	virtual bool clipsAtPortal() const { return true; }

	//For VM_WARP_CHASE
	virtual int getWarpPosition(vec3d *output) const;
    virtual int getWarpOrientation(matrix *output) const;
};

bool point_is_clipped_by_warp(const vec3d* point, WarpEffect* warp_effect);

// Alcubierre transit rendering interface. The hull image is solved on the CPU for the current
// camera (shipfx_alcubierre_prepare_frame) and read by the model renderer through the warp effect.
const AlcubierreHullOptics* shipfx_alcubierre_hull_optics(const WarpEffect* effect);
bool shipfx_alcubierre_optics_active(const object* objp);
// Scale of the thruster plume (flames, thruster glow, RCS, heat distortion) of a ship in a transit; 1 outside one.
float shipfx_alcubierre_plume_factor(const object* objp);
// True when the light of a point reaches the camera through the field of a transit other than `own_transit`.
bool shipfx_alcubierre_light_crosses_field(const vec3d& world, int own_transit);
// True when some transit has a field the camera can see through.
// The hull image of a ship whose arrival leg is over while light that crossed the field earlier is still on its way to the
// camera (nullptr for any other ship).
const AlcubierreHullOptics* shipfx_alcubierre_arrived_hull_optics(const object* objp);

bool shipfx_alcubierre_has_transits();
bool shipfx_alcubierre_has_fields();

// True when some warp parameter set uses the Alcubierre drive or a transit has started: the lens shaders are worth compiling.

// Appends a line to the Alcubierre trace file (ALCUBIERRE_TRACE_FILE), if there is one.
void shipfx_alcubierre_trace_event(const char* text);

// Classifies an emitter by sample points on its extent (radius: how far it reaches around them). 0: every point is behind a field
// (light bent by it); 1: no point is; 2: some are, and *straddle_transit is the field they straddle.
int shipfx_alcubierre_classify_points(const vec3d* points, int count, float radius, int own_transit, int* straddle_transit);
// For a camera-facing sprite that reaches beyond the view: nine sample points on the part of it that is inside the view
// (a 3 x 3 grid in the plane of the sprite). Returns 0 when the sprite lies inside the view, is out of it or is behind the
// camera, which leaves the caller's own sample points in use.
int shipfx_alcubierre_visible_sprite_points(const vec3d& centre, float radius, vec3d* points);
void shipfx_alcubierre_prepare_frame();
// Solves what light reaches each transiting hull through its bubble wall (MODEL.md section 7a, item 5). Call after
// every light of the frame has been added and before the hulls are queued.
void shipfx_alcubierre_prepare_hull_lighting();
// A transiting hull is drawn once per image set (0, then 1); this selects the set that the next queue calls use.
void shipfx_alcubierre_set_image_set(int set);
// Which of the hull images is being queued (0 is the first; the others repeat the same ship).
int shipfx_alcubierre_image_set();
// Doppler-shifts an RGB colour by the frequency ratio g, the way the hull shader does.
void shipfx_alcubierre_tint(float g, float& red, float& green, float& blue);
void shipfx_alcubierre_queue_proxies(model_draw_list* scene);
bool shipfx_alcubierre_has_proxies();
bool shipfx_alcubierre_bubble_view(int transit_id, AlcubierreBubbleView& view);

//********************-----CLASS: WE_Default-----********************//
#define WE_DEFAULT_NUM_STAGES			2
class WE_Default : public WarpEffect
{
private:
	//portal object
	int m_portal_objnum = -1;
	bool m_visual_alcubierre = false;
	int m_visual_transit = -1;

	//ship data
	vec3d actual_local_center;	// center of the ship, not necessarily the model origin
	float half_length;			// half the length of the ship, or the docked assembly
	float warping_dist;			// distance to go through the effect (which is the full length)
	float warping_time;			// time to go through the effect
	float warping_speed;		// speed to go through the effect

	void compute_warpout_stuff(float *ship_move_time, vec3d *warp_pos);

	//Total data
	int total_time_start;
	int total_time_end;
	//Stage data
	int stage_time_start;
	int	stage_time_end;			// pops when ship is completely warped out or warped in.  Used for both warp in and out.

	//Data "storage"
	int stage_duration[WE_DEFAULT_NUM_STAGES + 1] = { 0 };

	//sweeper polygon and clip effect
	vec3d	pos = vmd_zero_vector;
	vec3d	fvec = vmd_zero_vector;
	float	radius = 0.0f;

public:
	explicit WE_Default(int objnum, WarpDirection n_direction, bool visual_alcubierre = false);
	bool isVisualAlcubierre() const override { return m_visual_alcubierre; }
	void warpAbort() override;

	int warpStart() override;
	int warpFrame(float frametime) override;
	int warpShipClip(model_render_params *render_info) override;
	int warpShipRender() override;

	int getWarpPosition(vec3d *output) const override;
    int getWarpOrientation(matrix *output) const override;
};

//********************-----CLASS: WE_BSG-----********************//
#define WE_BSG_NUM_STAGES				2
class WE_BSG : public WarpEffect
{
private:
	//Total data
	int total_time_start;
	int total_time_end;
	//Stage data
	int stage;
	int stage_time_start;
	int	stage_time_end;			// pops when ship is completely warped out or warped in.  Used for both warp in and out.

	//Data "storage"
	int stage_duration[WE_BSG_NUM_STAGES];

	//anim
	int anim;
	int anim_nframes;
	int anim_fps;
	int anim_total_time;
	int shockwave;
	int shockwave_nframes;
	int shockwave_fps;
	int shockwave_total_time;

	vec3d	autocenter;
	float	z_offset_max;
	float	z_offset_min;
	float	tube_radius;
	float   shockwave_radius;

	//*****Per-instance
	vec3d pos;
	//Sound
	float snd_range_factor;
	sound_handle snd_start;
	game_snd *snd_start_gs;
	sound_handle snd_end;
	game_snd *snd_end_gs;

public:
	explicit WE_BSG(int objnum, WarpDirection n_direction);
	~WE_BSG() override;

	void pageIn() override;

	int warpStart() override;
	int warpFrame(float frametime) override;
	int warpShipClip(model_render_params *render_info) override;
	int warpShipRender() override;
	int warpEnd() override;

	int getWarpPosition(vec3d *output) const override;
	int getWarpOrientation(matrix *output) const override;
};

//********************-----CLASS: WE_Homeworld-----********************//
#define WE_HOMEWORLD_NUM_STAGES			6
class WE_Homeworld : public WarpEffect
{
private:
	//Total data
	int total_time_start;
	int total_time_end;
	//Stage data
	int stage;
	int stage_time_start;
	int	stage_time_end;			// pops when ship is completely warped out or warped in.  Used for both warp in and out.

	//Data "storage"
	int stage_duration[WE_HOMEWORLD_NUM_STAGES];

	//anim
	int anim;
	int anim_nframes;
	int anim_fps;

	//sound
	sound_handle snd;
	float snd_range_factor;
	game_snd *snd_gs;

	//sweeper polygon and clip effect
	vec3d	pos;
	vec3d	fvec;
	float	width;
	float	width_full;
	float	height;
	float	height_full;
	float	z_offset_min;
	float	z_offset_max;
public:
	explicit WE_Homeworld(int objnum, WarpDirection n_direction);
	~WE_Homeworld() override;

	int warpStart() override;
	int warpFrame(float frametime) override;
	int warpShipClip(model_render_params *render_info) override;
	int warpShipRender() override;
	int warpEnd() override;

	int getWarpPosition(vec3d *output) const override;
    int getWarpOrientation(matrix *output) const override;
};

//********************-----CLASS: WE_Hyperspace----********************//
class WE_Hyperspace : public WarpEffect
{
private:
	//Total data
	int total_time_start;
	int total_duration;
	int total_time_end;
	float accel_or_decel_exp;
	float initial_velocity;

	//sweeper polygon and clip effect
	vec3d	pos_final;
	float	scale_factor;
	
	//Sound
	float snd_range_factor;
	sound_handle snd_start;
	game_snd *snd_start_gs;
	sound_handle snd_end;
	game_snd *snd_end_gs;	
	
public:
	explicit WE_Hyperspace(int objnum, WarpDirection n_direction);

	int warpStart() override;
	int warpFrame(float frametime) override;
	int warpEnd() override;	
};


class shadow_render_list;

void shipfx_shadow_render_blowup(shadow_render_list* shadow_list, ship* shipp);

#endif
