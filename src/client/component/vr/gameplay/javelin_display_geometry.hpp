#pragma once
#include "weapon_interaction.hpp"
#include "native_muzzle_contract.hpp"

namespace vr::gameplay::weapons::javelin_screen
{
	// Native javelinhud.lua uses a 1280x720 design canvas and aspect/1.78 widths.
	// The GPU capture's per-eye dimensions are storage, not the art's aspect.
	inline constexpr unsigned canvas_width=1280,canvas_height=720;
	inline constexpr float canvas_aspect=float(canvas_width)/canvas_height;
	inline float optical_half_y(float native_ads_fov) noexcept
	{
		// H2's WeaponDef ADS FOV is horizontal at 4:3. This reproduces the
		// witnessed 25-degree definition -> 0.166271 vertical half tangent.
		return std::isfinite(native_ads_fov) && native_ads_fov>1 && native_ads_fov<179 ?
			std::tan(native_ads_fov*.00872664626f)*.75f : 0.f;
	}
	// MWR: the Stinger (maps/_stinger) locks through the same Target_IsInCircle
	// projection as the Javelin's Target_IsInRect, so it shares this display.
	inline bool display_profile(std::string_view profile) noexcept {return profile=="javelin" || profile=="stinger";}
	// Stinger: no CLU eyepiece. Shouldered = the eye beside the tube (lateral),
	// behind its muzzle, looking along it.
	inline bool shouldered(const muzzle_frame& muzzle,bool active) noexcept
	{
		using namespace hands;
		if(!valid_geometry(muzzle) || !std::isfinite(muzzle.units_per_meter) || muzzle.units_per_meter<=0 || muzzle.units_per_meter>10000)return false;
		const auto& f=muzzle.axis[0];
		const auto d=scale(sub(muzzle.head_position,muzzle.position),1.f/muzzle.units_per_meter);
		const float along=-dot(d,f),facing=dot(muzzle.head_forward,f);
		const float lateral=length(add(d,scale(f,along)));
		return std::isfinite(lateral) && std::isfinite(facing) && along>.15f && along<1.8f &&
			lateral<(active?.28f:.20f) && facing>(active?.6427876f:.8660254f);
	}
	inline bool clu_frame(const muzzle_frame& muzzle,hands::vec& center,hands::vec& forward,hands::vec& right,hands::vec& up) noexcept
	{
		using namespace hands;
		if(!valid_geometry(muzzle) || !std::isfinite(muzzle.units_per_meter) || muzzle.units_per_meter<=0 || muzzle.units_per_meter>10000)return false;
		const auto* contract=reviewed_muzzle("viewmodel_javelin") /* MWR model; H2 h2_viewmodel_javelin_base */;
		if(!contract)return false;
		const auto transform=[&](vec v) {
			v=rotate(conjugate(normalize(contract->muzzle.rotation)),v);vec world{};
			for(unsigned i=0;i<3;++i)world=add(world,scale(muzzle.axis[i],v[i]));return world;
		};
		// Measured actual rear CLU aperture, not the muzzle or distant tag_view.
		center=add(muzzle.position,transform(sub(vec{-.052678456f*39.37007874f,.1841611f*39.37007874f,.0056947f*39.37007874f},contract->muzzle.position)));
		const auto raw_forward=transform({1,0,0});
		const auto raw_left=transform({0,1,0});
		const float forward_len=length(raw_forward),left_len=length(raw_left);
		if(!std::isfinite(forward_len) || forward_len<.001f || !std::isfinite(left_len) || left_len<.001f)return false;
		forward=scale(raw_forward,1.f/forward_len);
		const auto left=scale(raw_left,1.f/left_len);
		const auto raw_up=cross(forward,left);
		const float up_len=length(raw_up);
		if(!std::isfinite(up_len) || up_len<.001f)return false;
		right=scale(left,-1.f);
		up=scale(raw_up,1.f/up_len);
		for(const auto* v:{&center,&forward,&right,&up})
			for(float c:*v)if(!std::isfinite(c))return false;
		return true;
	}
	inline bool near_eyepiece(const muzzle_frame& muzzle,bool active) noexcept
	{
		if(muzzle.profile_id=="stinger")return shouldered(muzzle,active);
		using namespace hands;
		vec center{},forward{},right{},up{};
		if(!clu_frame(muzzle,center,forward,right,up))return false;
		const auto delta=scale(sub(muzzle.head_position,center),1.f/muzzle.units_per_meter);
		for(float v:delta)if(!std::isfinite(v))return false;
		const float distance=length(delta),behind=-dot(delta,forward),facing=dot(muzzle.head_forward,forward);
		// Comfortable near-eye envelope for the physical on-weapon CLU screen.
		// A wider exit band prevents boundary chatter.
		return std::isfinite(facing) && distance<=(active?.42f:.32f) && behind>=.005f && facing>=(active?.50f:.72f);
	}
}
