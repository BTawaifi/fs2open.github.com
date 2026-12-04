// g++ -std=c++17 -O2 -Icode tools/alcubierre/tests/test_departure_clearance.cpp -o departure-clearance
#include "ship/alcubierre_departure_clearance.h"

#include <cassert>
#include <cmath>
#include <cstdio>

int main()
{
	using namespace alcubierre;
	assert(manual_departure_seconds(1.5) == 6.0);
	assert(manual_departure_seconds(10.0) == 10.0);
	const auto flight = make_departure({}, {0, 0, 1}, 0.0, manual_departure_seconds(1.5));
	assert(flight.leg_length() == 12000.0);
	const double finish = flight.lead_time + flight.leg_time;
	const double accel = 1.875 * flight.peak_speed / flight.leg_time;
	const auto path = [&](double t) { return center(flight, t); };
	const ClearanceHull fighter{{}, {}, {8, 5, 12}};
	const ClearanceHull capital{{0, 0, 10000}, {}, {120, 45, 520}};

	const auto hit = first_departure_contact(fighter, capital, 0.0, finish, accel, path);
	assert(hit && *hit < finish);
	const double contact_z = path(*hit).z;
	assert(std::fabs(contact_z - (10000.0 - capital.half.z - fighter.half.z)) < 0.15);

	const ClearanceHull near_miss{{130, 0, 10000}, {}, capital.half};
	assert(!first_departure_contact(fighter, near_miss, 0.0, finish, accel, path));
	const ClearanceHull beyond{{0, 0, 13000}, {}, capital.half};
	assert(!first_departure_contact(fighter, beyond, 0.0, finish, accel, path));
	assert(!first_departure_contact(fighter, capital, 3.0, 3.0, accel, path));

	// A moving ship crosses the projected trajectory between two frames.
	const auto crossing = [&](double t) {
		return path(t) + Vec3{(t - *hit) * 300.0, 0.0, 0.0};
	};
	assert(first_departure_contact(fighter, capital, *hit - 0.05, *hit + 0.05, accel, crossing));

	// Completion cannot bypass a solid hit in the last frame.
	const ClearanceHull final_box{{0, 0, 11999}, {}, {2, 2, 0.5}};
	assert(first_departure_contact(fighter, final_box, finish - 0.04, finish, accel, path));
	// A closing contact exactly at the departure endpoint must also win.
	const ClearanceHull exact_end{{0, 0, 12012.5}, {}, {2, 2, 0.5}};
	assert(first_departure_contact(fighter, exact_end, finish - 0.04, finish, accel, path));
	// Purely tangential travel along a hull side is not a collision.
	const ClearanceHull grazing{{10, 0, 11999}, {}, {2, 2, 0.5}};
	assert(!first_departure_contact(fighter, grazing, finish - 0.04, finish, accel, path));
	std::puts("Alcubierre departure clearance regressions passed");
}
