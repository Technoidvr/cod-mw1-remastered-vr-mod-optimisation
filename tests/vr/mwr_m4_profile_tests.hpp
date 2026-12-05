#pragma once
#include "component/vr/gameplay/weapon_profiles.hpp"
#include "component/vr/gameplay/weapons/m4/profile.hpp"
#include <array>
#include <iostream>
#include <string_view>
#include <vector>

// MWR M4 (viewmodel_m4a1_sp) support grip through the real registry. With the
// M203 model the support hand holds the launcher tube; without it the original
// grip stays. A selector result outside the registered entries is rejected by
// the registry ("unregistered variant"), which left the hands unposed in game.
namespace mwr_m4_profile_tests
{
	inline int run()
	{
		using namespace vr::gameplay::weapons;
		using namespace vr::gameplay::hands;
		int failed{};
		const auto check = [&](bool ok, const char* why) { if (!ok) { ++failed; std::cerr << "FAIL: " << why << '\n'; } };
		const auto same = [](const anchor& a, const anchor& b)
		{
			for (int i = 0; i < 3; ++i) if (a.position[i] != b.position[i]) return false;
			for (int i = 0; i < 4; ++i) if (a.rotation[i] != b.rotation[i]) return false;
			return true;
		};
		struct fixture
		{
			rig r{};
			std::array<bone_definition, 64> bones{};
			std::vector<model_definition> models;
			explicit fixture(bool m203)
			{
				// Glove 0..9, receiver 10..33 (24 bones), optional launcher 34..40.
				r.parent.fill(-1);
				r.arms[0].wrist = 0; r.arms[1].wrist = 1;
				r.gun = 10; r.count = 34;
				models = {{"viewhands_sas_woodland", 0, 10}, {"viewmodel_m4a1_sp", 10, 24}};
				for (int i = 10; i < 34; ++i) { r.weapon_bones[i] = true; r.parent[i] = i == 10 ? 9 : 10; bones[i].name = i == 10 ? "j_gun" : "receiver_part"; }
				bones[11].name = "tag_m203";
				if (m203)
				{
					models.push_back({"attach_h1_launcher_m203_vm", 34, 7});
					for (int i = 34; i < 41; ++i) { r.weapon_bones[i] = true; r.parent[i] = i == 34 ? 11 : 34; bones[i].name = "launcher_part"; }
					r.count = 41;
				}
				for (int i = 0; i < r.count; ++i) { bones[i].parent = r.parent[i]; bones[i].bind.rotation = {0, 0, 0, 1}; }
			}
			profile_match resolve() const { return select_profile(models, r, {bones.data(), size_t(r.count)}); }
		};

		const auto with_launcher = fixture(true).resolve();
		check(with_launcher.value != nullptr, "MWR M4 + M203 resolves a registered grip profile (not an unregistered variant)");
		if (with_launcher.value)
		{
			check(with_launcher.value->receiver == "viewmodel_m4a1_sp" && with_launcher.value->id == "mwr_m4",
				"MWR M4 + M203 keeps the M4 recipe id and receiver");
			check(same(with_launcher.value->wrists[0], m4::launcher_support),
				"MWR M4 + M203 support hand holds the launcher tube");
			check(same(with_launcher.value->wrists[1], m4::wrists[1]),
				"MWR M4 + M203 keeps the rear hand");
			check(with_launcher.value->reload != nullptr && with_launcher.value->reload->id == "mwr_m4",
				"MWR M4 + M203 keeps the M4 reload mechanics");
		}
		const auto bare = fixture(false).resolve();
		check(bare.value != nullptr && same(bare.value->wrists[0], m4::wrists[0]),
			"MWR M4 without M203 keeps its original support grip");
		check(bare.value != with_launcher.value, "MWR M4 variants are distinct registered entries");
		return failed;
	}
}
