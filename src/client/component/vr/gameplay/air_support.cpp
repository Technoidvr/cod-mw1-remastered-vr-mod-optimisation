#include <std_include.hpp>
#include "air_support.hpp"
#include "native_action_slots.hpp"
#include "weapon_carry_runtime.hpp"
#include "native_ammunition.hpp"
#include "chest_equipment.hpp"
#include "native_carry.hpp"
#include "../head_pose_bridge.hpp"
#include "../digital_button_gate.hpp"
#include "../eye_composition.hpp"
#include "../world_beam_renderer.hpp"
#include "../controller_haptics.hpp"
#include "../engine_stereo_view.hpp"
#include "component/command.hpp"
#include "component/console.hpp"
#include "component/scheduler.hpp"
#include "component/scripting.hpp"
#include "game/scripting/execution.hpp"
#include "game/game.hpp"
#include "loader/component_loader.hpp"
#include <utils/native_memory.hpp>

namespace vr::gameplay::air_support
{
	namespace
	{
		using vec = head_pose_bridge::vector3;
		constexpr std::string_view device = "cobra_air_support";
		std::atomic<int> pointer{-1};
		std::atomic<int> visual_hand{-1};
		int pending_hand{-1};
		std::chrono::steady_clock::time_point pending_at{};
		int gesture_hand{-1};
		std::array<controller_input::digital_press_gate, 2> grips{};
		std::string previous_weapon;
		// The VR carry stows the held gun when the designator is selected. Draw it
		// back into the same hand once the designator is put away or fired.
		struct remembered {weapons::carry::identity id{};vr::hand hand{vr::hand::none};};
		remembered restore{};
		bool was_active{};
		std::chrono::steady_clock::time_point ended{};
		std::atomic_uint64_t restores{};
		std::atomic_uint64_t selections{}, cancels{}, views{};
		std::atomic<const char*> reason{"waiting"};
		bool running{true};
		struct laser_state
		{
			bool valid{};
			bool ready{};
			bool firing{};
			int hand{-1};
			vec start{};
			vec hit{};
			std::chrono::steady_clock::time_point at{};
		};
		std::mutex laser_mutex;
		laser_state published_laser{};
		std::chrono::steady_clock::time_point laser_haptic_at{};
		thread_local world_beam::renderer laser_renderer;
		eye_composition::consumer_registration laser_registration;
		bool at_vest_slot(const head_pose_bridge::spatial_frame& frame, const controller_input::frame& input, int h) noexcept
		{
			head_pose_bridge::world_pose hand{};
			if (!input.grip[h].valid || !head_pose_bridge::tracking_to_world(frame, input.grip[h].tracking, hand)) return false;
			return equipment::air_support_grab_distance(frame, equipment::locate_chest(frame), hand.position) <= 1.0f;
		}
		const char* weapon_name(std::uint32_t token) noexcept
		{
			const auto index = token & 0x1ff;
			if (!index) return nullptr;
			const auto* definition = game::weapon_defs[index];
			const char* name{};
			return definition && utils::native_memory::read_bytes(&name, &definition->szInternalName, sizeof(name)) ? name : nullptr;
		}
		std::uint32_t current_weapon() noexcept
		{
			std::uint32_t token{};
			utils::native_memory::read_bytes(&token, reinterpret_cast<const std::byte*>(&game::g_entities[0]) + 0x80, sizeof(token));
			return token & 0x1ff;
		}
		struct slot {int index{-1};std::uint32_t weapon{};};
		// MWR action slots: types ps+0x1DE0, weapons ps+0x1DF0 (native_action_slots).
		slot designator_slot() noexcept
		{
			const auto* ps = reinterpret_cast<const std::byte*>(game::g_entities[0].client);
			if (!ps) return {};
			for (int i = 0; i < 4; ++i)
			{
				std::uint32_t type{}, weapon{};
				if (!utils::native_memory::read_bytes(&type, ps + 0x1de0 + i * 4, 4) ||
					!utils::native_memory::read_bytes(&weapon, ps + 0x1df0 + i * 4, 4)) return {};
				const auto* name = type == 1 ? weapon_name(weapon) : nullptr;
				if (name && std::string_view(name) == device) return {i, weapon};
			}
			return {};
		}
		bool selected() noexcept
		{
			const auto* name = weapon_name(current_weapon());
			return name && std::string_view(name) == device;
		}
		// The hand at the side of the head, ear height, as a radio handset.
		bool at_ear(const head_pose_bridge::spatial_frame& frame, const controller_input::frame& input, int h) noexcept
		{
			head_pose_bridge::world_pose hand;
			if (!input.grip[h].valid || !head_pose_bridge::tracking_to_world(frame, input.grip[h].tracking, hand)) return false;
			vec d{};
			for (int i = 0; i < 3; ++i) d[i] = (hand.position[i] - frame.head_position[i]) / frame.units_per_meter;
			float lateral{}, forward{};
			for (int i = 0; i < 3; ++i) {forward += d[i] * frame.head_yaw_axis[0][i];lateral += d[i] * frame.head_yaw_axis[1][i];}
			const float side = h == 0 ? lateral : -lateral; // Left hand on the left side.
			return side >= .05f && side <= .25f && std::abs(forward) <= .15f && std::abs(d[2]) <= .15f;
		}
		void tick()
		{
			if (!running || !game::CL_IsCgameInitialized() || !game::g_entities[0].client) {pointer = -1;visual_hand = -1;pending_hand = -1;return;}
			const auto s = designator_slot();
			const bool active = selected();
			if (!s.weapon && !active) {pointer = -1;visual_hand = -1;gesture_hand = -1;pending_hand = -1;reason = "no air support slot";return;}
			const auto input = controller_input::latest_interaction();
			head_pose_bridge::spatial_frame frame;
			const bool tracked = input.focused && head_pose_bridge::get_spatial_frame(frame) && frame.generation == input.reference_generation;
			const auto now = std::chrono::steady_clock::now();
			for (int h = 0; h < 2; ++h)
			{
				if (!grips[h].consume(input.squeeze[h]) || !tracked || (!at_vest_slot(frame, input, h) && !at_ear(frame, input, h))) continue;
				if (!active && pending_hand < 0 && s.weapon)
				{
					const auto* name = weapon_name(current_weapon());
					previous_weapon = name ? name : "";
					gesture_hand = h;
					pending_hand = h;
					pending_at = now;
					visual_hand.store(h);
					restore = {};
					for (const auto& held : weapons::carry::held_instances())
						if (held.id && vr::valid_hand(held.owner.rear)) restore = {held.id, held.owner.rear};
					equipment::action_slots::request(unsigned(s.index), 1, s.weapon);
					controller_haptics::request(h, {0.06f, 220.f, 0.85f, input.reference_generation, input.sampled_at});
					++selections;reason = "designator requested";
				}
				else if (active || pending_hand >= 0)
				{
					pending_hand = -1;
					if (active)
					{
						try
						{
							const scripting::entity player{game::scr_entref_t{0, 0}};
							if (!previous_weapon.empty()) player.call("switchtoweapon", {previous_weapon});
							++cancels;reason = "designator put away";
						}
						catch (...) {reason = "put away rejected";}
					}
					controller_haptics::request(h, {0.04f, 140.f, 0.45f, input.reference_generation, input.sampled_at});
				}
			}
			if (active && pending_hand >= 0)
			{
				pending_hand = -1;
				if (tracked && gesture_hand >= 0 && gesture_hand < 2)
					controller_haptics::request(gesture_hand, {0.08f, 300.f, 0.90f, input.reference_generation, input.sampled_at});
			}
			else if (!active && pending_hand >= 0 && now - pending_at > 2500ms)
			{
				if (tracked && pending_hand < 2)
					controller_haptics::request(pending_hand, {0.10f, 80.f, 0.60f, input.reference_generation, input.sampled_at});
				pending_hand = -1;
			}
			if (was_active && !active) ended = now;
			was_active = active;
			if (!active && restore.id && vr::valid_hand(restore.hand))
			{
				if (now - ended > 3s) restore = {};
				else if (weapons::carry::hand_has_weapon(restore.hand)) restore = {}; // Already back in hand.
				else
				{
					for (const auto& item : weapons::carry::visible_instances(false))
						if (item.id == restore.id && weapons::carry::ordinary_slot(item.at))
						{
							if (weapons::carry::debug_draw(item.at, restore.hand)) {++restores;restore = {};}
							break;
						}
				}
			}
			if (active && gesture_hand < 0) gesture_hand = 0; // Selected natively (keyboard).
			pointer = active ? gesture_hand : -1;
			visual_hand = active ? gesture_hand : pending_hand;
			if (active) reason = "designating";
			laser_state next_laser{};
			const int vh = visual_hand.load();
			if ((active || pending_hand >= 0) && vh >= 0 && vh < 2 && tracked && input.aim[vh].valid)
			{
				head_pose_bridge::world_pose aim_pose{};
				if (head_pose_bridge::tracking_to_world(frame, input.aim[vh].tracking, aim_pose))
				{
					const vec start = aim_pose.position;
					const vec fwd = aim_pose.axis[0];
					const vec end{start[0] + fwd[0] * 12000.f, start[1] + fwd[1] * 12000.f, start[2] + fwd[2] * 12000.f};
					game::trace_t tr{};
					game::Bounds pt{};
					game::G_TraceCapsule(&tr, start.data(), end.data(), &pt, 0, 0x2806831);
					const float frac = std::isfinite(tr.fraction) ? std::clamp(tr.fraction, 0.01f, 1.f) : 1.f;
					const vec hit{start[0] + (end[0] - start[0]) * frac,
						start[1] + (end[1] - start[1]) * frac,
						start[2] + (end[2] - start[2]) * frac};
					const bool firing = (input.trigger[vh].active && input.trigger[vh].down) ||
						(input.trigger[1 - vh].active && input.trigger[1 - vh].down);
					next_laser = {true, active, active && firing, vh, start, hit, now};
					if (active && firing && now - laser_haptic_at >= 140ms)
					{
						controller_haptics::request(vh, {0.05f, 175.f, 0.72f, input.reference_generation, input.sampled_at});
						laser_haptic_at = now;
					}
				}
			}
			{
				const std::lock_guard lock(laser_mutex);
				published_laser = next_laser;
			}
		}
		void compose_laser(const eye_composition::event& event, ID3D11DeviceContext* context,
			ID3D11ShaderResourceView*, ID3D11RenderTargetView* target) noexcept
		{
			if (!context || !target || event.eye >= 2) return;
			laser_state ls{};
			{
				const std::lock_guard lock(laser_mutex);
				ls = published_laser;
			}
			if (!ls.valid || std::chrono::steady_clock::now() - ls.at > 500ms) return;
			spatial_panel::matrix vp{};
			std::memcpy(vp.data(), event.views.eyes[event.eye].bytes.data() + engine_stereo_view::h2_current_view_projection_offset, sizeof(vp));
			const auto& eye = event.model_origins.eyes[event.eye];
			const auto project_pt = [&](const vec& p) noexcept
			{
				spatial_panel::vec4 out{};
				for (unsigned c = 0; c < 4; ++c)
				{
					out[c] = vp[12 + c];
					for (unsigned a = 0; a < 3; ++a)
						out[c] += (p[a] - eye[a]) * vp[a * 4 + c];
				}
				return out;
			};
			const auto vsub = [](const vec& a, const vec& b) noexcept { return vec{a[0] - b[0], a[1] - b[1], a[2] - b[2]}; };
			const auto vadd = [](const vec& a, const vec& b) noexcept { return vec{a[0] + b[0], a[1] + b[1], a[2] + b[2]}; };
			const auto vmul = [](const vec& a, float s) noexcept { return vec{a[0] * s, a[1] * s, a[2] * s}; };
			const auto vdot = [](const vec& a, const vec& b) noexcept { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
			const auto vcross = [](const vec& a, const vec& b) noexcept { return vec{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; };
			const auto vlen = [&](const vec& a) noexcept { return std::sqrt(vdot(a, a)); };
			const auto vnorm = [&](const vec& a) noexcept { const float l = vlen(a); return l > 0.0001f ? vmul(a, 1.f / l) : vec{1, 0, 0}; };
			const vec dir = vsub(ls.hit, ls.start);
			const float dist = vlen(dir);
			if (!std::isfinite(dist) || dist < 4.f) return;
			const vec mid = vmul(vadd(ls.start, ls.hit), 0.5f);
			const vec to_eye = vnorm(vsub(vec{eye[0], eye[1], eye[2]}, mid));
			const vec side = vnorm(vcross(dir, to_eye));
			const float hw = 0.13f;
			world_beam::projected beam{};
			beam.spot = true;
			if (ls.ready)
			{
				beam.color = ls.firing ? spatial_panel::vec4{1.45f, 1.45f, 1.45f, 0.55f} : spatial_panel::vec4{0.95f, 0.95f, 0.95f, 0.30f};
			}
			else
			{
				const float t = static_cast<float>(std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count() % 100000) * 0.001f;
				const float pulse = 0.5f + 0.5f * std::sin(t * 10.f);
				beam.color = spatial_panel::vec4{1.15f, 0.55f, 0.08f, 0.14f + 0.16f * pulse};
			}
			beam.points[0] = project_pt(vsub(ls.start, vmul(side, hw)));
			beam.points[1] = project_pt(vadd(ls.start, vmul(side, hw)));
			beam.points[2] = project_pt(vsub(ls.hit, vmul(side, hw)));
			beam.points[3] = project_pt(vadd(ls.hit, vmul(side, hw)));
			const vec hit_to_eye = vnorm(vsub(vec{eye[0], eye[1], eye[2]}, ls.hit));
			const vec ref_up = std::abs(hit_to_eye[2]) < 0.9f ? vec{0, 0, 1} : vec{1, 0, 0};
			const vec sr = vnorm(vcross(ref_up, hit_to_eye));
			const vec su = vnorm(vcross(hit_to_eye, sr));
			const float spot_r = std::clamp(dist * 0.012f, 1.5f, 20.0f);
			beam.points[4] = project_pt(vadd(vsub(ls.hit, vmul(sr, spot_r)), vmul(su, -spot_r)));
			beam.points[5] = project_pt(vadd(vadd(ls.hit, vmul(sr, spot_r)), vmul(su, -spot_r)));
			beam.points[6] = project_pt(vadd(vsub(ls.hit, vmul(sr, spot_r)), vmul(su, spot_r)));
			beam.points[7] = project_pt(vadd(vadd(ls.hit, vmul(sr, spot_r)), vmul(su, spot_r)));
			(void)laser_renderer.draw(context, target, event.scene_depth, beam, event.width, event.height);
		}

		// Claymore (sniperescape action slot 4): Grip on the claymore shown on the torso
		// (below the grenades) takes it: the native claymore is selected. Keep Grip held and
		// lower that hand to the floor: it is fired once (plants at the feet, facing the
		// view), then the previous gun returns to the hand. Releasing Grip before the
		// floor puts it away. (Was Grip at the floor, which stole the Price pickup.)
		constexpr std::string_view claymore = "claymore";
		enum class plant_phase {idle, holstering, selecting, held, firing, returning};
		slot plant_slot{};
		int plant_retries{};
		int plant_hand{-1};
		plant_phase plant{};
		std::chrono::steady_clock::time_point plant_at{};
		std::string plant_previous;
		remembered plant_restore{};
		std::array<controller_input::digital_press_gate, 2> floor_grips{};
		std::atomic_bool plant_attack{};
		std::atomic_int claymore_held_hand{-1};
		std::atomic_uint64_t plants{};
		slot claymore_slot() noexcept
		{
			const auto* ps = reinterpret_cast<const std::byte*>(game::g_entities[0].client);
			if (!ps) return {};
			for (int i = 0; i < 4; ++i)
			{
				std::uint32_t type{}, weapon{};
				if (!utils::native_memory::read_bytes(&type, ps + 0x1de0 + i * 4, 4) ||
					!utils::native_memory::read_bytes(&weapon, ps + 0x1df0 + i * 4, 4)) return {};
				const auto* name = type == 1 ? weapon_name(weapon) : nullptr;
				if (name && std::string_view(name) == claymore) return {i, weapon};
			}
			return {};
		}
		bool at_floor(const head_pose_bridge::spatial_frame& frame, const controller_input::frame& input, int h) noexcept
		{
			head_pose_bridge::world_pose hand;
			const auto* ps = reinterpret_cast<const game::playerState_s*>(game::g_entities[0].client);
			if (!ps || !input.grip[h].valid || !head_pose_bridge::tracking_to_world(frame, input.grip[h].tracking, hand)) return false;
			return (hand.position[2] - ps->origin[2]) / frame.units_per_meter <= .35f;
		}
		bool at_torso_slot(const head_pose_bridge::spatial_frame& frame, const controller_input::frame& input, int h) noexcept
		{
			// The claymore shown on the torso below the grenades (chest_equipment).
			head_pose_bridge::world_pose hand;
			if (!input.grip[h].valid || !head_pose_bridge::tracking_to_world(frame, input.grip[h].tracking, hand)) return false;
			return equipment::claymore_grab_distance(frame, equipment::locate_chest(frame), hand.position) <= 1;
		}
		void put_away() noexcept
		{
			// Taken with empty hands: back to no weapon (the carry's empty-hand selection),
			// or the claymore stays selected and cannot be taken again.
			if (plant_previous.empty() || plant_previous == claymore) {(void)weapons::native_carry::select(0);return;}
			try
			{
				const scripting::entity player{game::scr_entref_t{0, 0}};
				player.call("switchtoweapon", {plant_previous});
			}
			catch (...) {}
		}
		void tick_claymore()
		{
			const auto s = claymore_slot();
			const auto* name = weapon_name(current_weapon());
			const bool active = name && std::string_view(name) == claymore;
			const auto now = std::chrono::steady_clock::now();
			const auto input = controller_input::latest_interaction();
			head_pose_bridge::spatial_frame frame;
			const bool tracked = input.focused && head_pose_bridge::get_spatial_frame(frame) && frame.generation == input.reference_generation;
			for (int h = 0; h < 2; ++h)
			{
				if (!floor_grips[h].consume(input.squeeze[h]) || !tracked || plant != plant_phase::idle || !s.weapon || active ||
					weapons::carry::hand_has_weapon(vr::hand(h)) || !at_torso_slot(frame, input, h)) continue;
				plant_hand = h;
				plant_previous = name ? name : "";
				plant_restore = {};
				for (const auto& held : weapons::carry::held_instances())
					if (held.id && vr::valid_hand(held.owner.rear)) plant_restore = {held.id, held.owner.rear};
				// The carry re-selects a held gun within a second (mock: usp back before
				// the plant; with empty hands it planted). Holster the held gun first and
				// draw it back into the same hand afterwards (returning phase).
				bool holstered{};
				if (plant_restore.id)
					for (const auto slot_at : {weapons::carry::location::right_waist, weapons::carry::location::left_waist, weapons::carry::location::right_back, weapons::carry::location::left_back})
						if (weapons::carry::debug_release(slot_at, false)) {holstered = true;break;}
				// Select once the holster's own native selection (none) has settled.
				plant_slot = s;plant_at = now;plant_retries = 0;
				if (holstered) {plant = plant_phase::holstering;reason = "claymore: holstering";}
				else {equipment::action_slots::request(unsigned(s.index), 1, s.weapon);plant = plant_phase::selecting;reason = "claymore requested";}
			}
			// Grip let go before the floor: put the claymore away, the gun comes back.
			const bool holding = plant_hand >= 0 && input.squeeze[plant_hand].active && input.squeeze[plant_hand].down;
			if (!holding && (plant == plant_phase::holstering || plant == plant_phase::selecting || plant == plant_phase::held))
			{
				if (active) put_away();
				plant = plant_phase::returning;plant_at = now;reason = "claymore put away";
			}
			switch (plant)
			{
			case plant_phase::holstering:
				if (now - plant_at > 400ms)
				{
					equipment::action_slots::request(unsigned(plant_slot.index), 1, plant_slot.weapon);
					plant = plant_phase::selecting;plant_at = now;reason = "claymore requested";
				}
				break;
			case plant_phase::selecting:
				// The raise animation runs before the native fire accepts the attack.
				if (active && now - plant_at > 700ms) {plant = plant_phase::held;plant_at = now;reason = "claymore in hand";}
				else if (!active && now - plant_at > 800ms && plant_retries < 3)
				{
					// A switch still settling (holster) can swallow the slot press: press again.
					equipment::action_slots::request(unsigned(plant_slot.index), 1, plant_slot.weapon);
					++plant_retries;plant_at = now;
				}
				else if (!active && now - plant_at > 800ms) {plant = plant_phase::returning;plant_at = now;}
				break;
			case plant_phase::held:
				// The raised claymore follows the grip down; at the floor it is planted.
				if (!active) {plant = plant_phase::returning;plant_at = now;}
				else if (tracked && at_floor(frame, input, plant_hand)) {plant = plant_phase::firing;plant_at = now;plant_attack = true;}
				break;
			case plant_phase::firing:
				// Hold, then release: the claymore is planted by the release animation.
				if (plant_attack && now - plant_at > 400ms) {plant_attack = false;plant_at = now;}
				else if (!plant_attack && (!active || now - plant_at > 1500ms))
				{
					++plants;plant = plant_phase::returning;plant_at = now;reason = "claymore planted";
					if (active) put_away();
				}
				break;
			case plant_phase::returning:
				if (plant_restore.id && !active && !weapons::carry::hand_has_weapon(plant_restore.hand))
					for (const auto& item : weapons::carry::visible_instances(false))
						if (item.id == plant_restore.id && weapons::carry::ordinary_slot(item.at))
						{
							if (weapons::carry::debug_draw(item.at, plant_restore.hand)) {++restores;plant_restore = {};}
							break;
						}
				if (!plant_restore.id || now - plant_at > 3s) {plant = plant_phase::idle;plant_restore = {};plant_hand = -1;}
				break;
			default:
				break;
			}
			const bool visible_in_hand = (plant == plant_phase::selecting && active) ||
				plant == plant_phase::held || plant == plant_phase::firing;
			claymore_held_hand.store(visible_in_hand ? plant_hand : -1);
		}
	}
	int pointing_hand() noexcept {return pointer.load();}
	int held_claymore_hand() noexcept {return claymore_held_hand.load();}
	int held_designator_hand() noexcept {return visual_hand.load();}
	bool available() noexcept {return designator_slot().weapon != 0 || selected();}
	bool plant_attack_requested() noexcept {return plant_attack.load();}
	bool apply_view(const controller_input::frame& input, float* angles, const float* delta_angles) noexcept
	{
		const int h = pointer.load();
		head_pose_bridge::spatial_frame frame;
		if (h < 0 || !input.focused || !input.aim[h].valid || !head_pose_bridge::get_spatial_frame(frame) ||
			frame.generation != input.reference_generation) return false;
		// Pointing direction (OpenXR -Z) in the HMD tracking reference, H2 axes.
		const auto& r = frame.reference.orientation;const auto& o = input.aim[h].tracking.orientation;
		vec t{}, local{};
		for (int i = 0; i < 3; ++i) t[i] = -o[i][2];
		for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) local[i] += r[j][i] * t[j];
		const vec forward{-local[2], -local[0], local[1]};
		const float horizontal = std::hypot(forward[0], forward[1]);
		if (!(horizontal > .05f)) return false;
		const float pitch = std::atan2(forward[2], horizontal) * 57.29577951308232f;
		const float yaw = std::atan2(forward[1], forward[0]) * 57.29577951308232f;
		if (!head_pose_bridge::apply_game_view_local(angles, delta_angles, pitch, yaw)) return false;
		++views;
		return true;
	}
	class component final : public component_interface
	{
	public:
		void post_unpack() override
		{
			scheduler::loop(tick, scheduler::pipeline::server);
			scheduler::loop([] {if (running && game::CL_IsCgameInitialized() && game::g_entities[0].client) tick_claymore();}, scheduler::pipeline::server);
			laser_registration = eye_composition::register_consumer(compose_laser, eye_composition::layer::air_support_laser);
			scripting::on_level_start([] {pointer = -1;visual_hand = -1;pending_hand = -1;gesture_hand = -1;previous_weapon.clear();grips = {};plant = plant_phase::idle;plant_attack = false;claymore_held_hand = -1;floor_grips = {};plant_hand = -1;const std::lock_guard lock(laser_mutex);published_laser = {};});
			command::add("vr_air_support_status", [] {
				console::info("[VR air support] slot=%d active=%d pointer=%d selections=%llu cancels=%llu views=%llu restores=%llu claymore_slot=%d plants=%llu plant_phase=%d reason=%s\n",
					designator_slot().index, int(selected()), pointer.load(), selections.load(), cancels.load(), views.load(), restores.load(), claymore_slot().index, plants.load(), int(plant), reason.load());
				const auto c = claymore_slot();
				const auto ammo = c.weapon ? weapons::native_ammunition::observe_carried(game::g_entities[0].client, c.weapon) : weapons::native_ammunition::snapshot{};
				console::info("[VR claymore] valid=%d loaded=%d reserve=%d\n", int(ammo.valid), int(ammo.loaded), int(ammo.reserve));
			});
		}
		void pre_destroy() override {running = false;laser_registration.reset();}
	};
}
REGISTER_COMPONENT(vr::gameplay::air_support::component)
