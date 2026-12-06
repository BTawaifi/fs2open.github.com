#ifndef FS2OPEN_STOCK_MOVING_SHIP_COLLISION_H
#define FS2OPEN_STOCK_MOVING_SHIP_COLLISION_H

class object;
struct vec3d;
struct collision_info_struct;

// These pair queries identify a winning unflagged articulated ship contact.
// Only the ship response handlers use the marker, after script overrides decline.
int asteroid_check_collision_with_stock_ship_response(object* asteroid, object* ship, vec3d* hitpos,
	collision_info_struct* hit, bool& stock_moving_ship_hit);
int debris_check_collision_with_stock_ship_response(object* debris, object* ship, vec3d* hitpos,
	collision_info_struct* hit, bool& stock_moving_ship_hit);
void refresh_stock_moving_ship_velocity(collision_info_struct& hit);

#endif
