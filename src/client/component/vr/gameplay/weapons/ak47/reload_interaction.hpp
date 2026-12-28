#pragma once
#include "../../physical_reload_configuration.hpp"
#include "../../part_grip_pose.hpp"
#include "../../magazine_manipulation.hpp"

namespace vr::gameplay::weapons::ak47
{
	// Metres. Pull follows the initial native forward/downward exit. A new
	// magazine approaches the rear latch toward +X; proximity alone cannot eject.
	// User (headset, 2026-12-02): knocking the old magazine out with the new one
	// was too hard. Wider contact (5.5 cm, below the unchanged 7.5 cm rearm
	// separation), shorter run-up (8 mm) and a lighter tap (0.12 m/s, still above
	// the 0.1 m/s drift the safety tests reject).
	inline constexpr auto manual_magazine = []
	{
		auto p = physical_reload::rocking_magazine({.35f, 0, -.93674970f});
		p.latch_radius = .055f;
		p.latch_min_speed = .12f;
		p.latch_min_travel = .008f;
		return p;
	}();
	// Rock-in: the front lug sits ~1.1 in ahead of the magazine top centre.
	// User (headset, 2026-12-02): the rotation felt too long. Keep the rock, but
	// hook within 5 cm, arm at 7 degrees, and seat after rocking back 8 degrees
	// from the steepest tilt (at most 22 degrees) or at 5 degrees from rest.
	// Rock-out unlatches at arm_degrees + 2 = 9 degrees.
	inline constexpr physical_reload::rock_in rock{.lug_forward = 1.1f,
	                                               .hook_radius = .075f,
	                                               .arm_degrees = 5.f,
	                                               .seat_degrees = 4.f,
	                                               .max_degrees = 55.f,
	                                               .lateral_degrees = 30.f,
	                                               .seat_rotation = 5.f,
	                                               .seat_ceiling = 28.f,
	                                               .hold_radius = .18f,
	                                               .hold_lateral_degrees = 50.f};
	// j_bolt2 travels 9.35 cm on pullout_first. User (headset, 2026-10-30): the
	// handle should retreat to the rear of the receiver cover cut-out, ~12.5 cm
	// on a real AKM. It reciprocates on firing and always returns forward after
	// release, including over an empty magazine.
	inline constexpr physical_reload::profile reload_interaction{
	    .waist_radius = physical_reload::defaults::waist_radius_m,
	    .slide_radius = part_grip_capture::radius_m,
	    .slide_stroke = .125f,
	    .locked_travel = 0.f,
	    .full_stroke = .118f,
	    .slide_lateral_limit = physical_reload::defaults::slide_lateral_limit_m,
	    .well_radius = physical_reload::defaults::well_radius_m,
	    .well_contact_depth = physical_reload::defaults::well_contact_depth_m,
	    .insertion_cosine = physical_reload::defaults::insertion_cosine,
	    .max_contact_step = physical_reload::defaults::max_contact_step_m,
	    .slide_axis = {-.999791f, 0, -.020444f},
	    .well_capture_below = physical_reload::defaults::well_capture_below_m,
	    .slide_pose_count = 2,
	    .motion = physical_reload::action_motion::reciprocating_slide,
	    .manual_magazine = &manual_magazine,
	    .rock = &rock,
	};
}
