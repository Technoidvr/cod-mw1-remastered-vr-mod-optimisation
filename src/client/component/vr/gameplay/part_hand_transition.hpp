#pragma once
#include "hands/pose_solver.hpp"
#include "weapon_holding.hpp"
#include "../controller_input.hpp"

namespace vr::gameplay::hands
{
	// Presentation offsets only. Raw controller samples and mechanical contacts
	// never pass through this transition. Keys describe attachment changes, not
	// continuously changing travel/rotation within one grasp.
	enum class part_hand_attachment : unsigned
	{
		free, magazine, seated_magazine, action, belt_cover, belt_bridge,
		rack, shell, barrel, underbarrel_action, underbarrel_round, sensor, loader, rocket
	};
	class part_hand_transition
	{
		using clock=controller_input::clock;
		vec offset_{}, error_{};
		quat rot_offset_{0, 0, 0, 1}, rot_error_{0, 0, 0, 1};
		part_hand_attachment attachment_{};
		clock::time_point started_{}, last_{};
		std::uint64_t reference_{}, assembly_{}, revision_{}, grasp_{};
		weapons::weapon_identity weapon_{};
		bool observed_{};
	public:
		inline static constexpr float seconds=.09f;
		void reset() noexcept {*this={};}
		vec update(part_hand_attachment attachment,anchor tracked,vec desired,vec initial,
			const weapons::hold& owner,std::uint64_t assembly,std::uint64_t reference,
			clock::time_point now,float units,bool active,std::uint64_t grasp=0) noexcept
		{
			if(!active || !std::isfinite(units) || units<=0) {reset();return desired;}
			for(const auto& p:{tracked.position,desired,initial})for(float x:p)
				if(!std::isfinite(x)){reset();return desired;}
			float norm{};for(float x:tracked.rotation)norm+=x*x;
			if(!std::isfinite(norm) || norm<.5f || norm>1.5f){reset();return desired;}
			const auto inverse=conjugate(normalize(tracked.rotation));
			const auto local=[&](vec p){return scale(rotate(inverse,sub(p,tracked.position)),1/units);};
			const auto target=local(desired);
			if(!observed_ || weapon_!=owner.id() || revision_!=owner.rear_revision || assembly_!=assembly ||
				reference_!=reference || now<last_ || now-last_>std::chrono::milliseconds(150))
			{
				// Rebase from this frame's unmodified hand on discontinuity; never
				// animate an offset from a previous weapon or tracking universe.
				offset_=local(initial);attachment_=part_hand_attachment::free;error_={};observed_=true;
			}
			if(attachment!=attachment_ || (attachment!=part_hand_attachment::free && grasp!=grasp_))
			{error_=sub(offset_,target);started_=now;attachment_=attachment;}
			const float t=std::clamp(std::chrono::duration<float>(now-started_).count()/seconds,0.f,1.f);
			const float remaining=1-t*t*(3-2*t);
			offset_=add(target,scale(error_,remaining));
			weapon_=owner.id();revision_=owner.rear_revision;assembly_=assembly;reference_=reference;last_=now;grasp_=grasp;
			return add(tracked.position,rotate(tracked.rotation,scale(offset_,units)));
		}
		anchor update_pose(part_hand_attachment attachment,anchor tracked,anchor desired,anchor initial,
			const weapons::hold& owner,std::uint64_t assembly,std::uint64_t reference,
			clock::time_point now,float units,bool active,std::uint64_t grasp=0) noexcept
		{
			if(!active || !std::isfinite(units) || units<=0) {reset();return desired;}
			for(const auto& p:{tracked.position,desired.position,initial.position})for(float x:p)
				if(!std::isfinite(x)){reset();return desired;}
			for(const auto& q:{tracked.rotation,desired.rotation,initial.rotation})for(float x:q)
				if(!std::isfinite(x)){reset();return desired;}
			float norm{};for(float x:tracked.rotation)norm+=x*x;
			if(!std::isfinite(norm) || norm<.5f || norm>1.5f){reset();return desired;}
			const auto tracked_rot=normalize(tracked.rotation);
			const auto inv_rot=conjugate(tracked_rot);
			const auto local_pos=[&](vec p){return scale(rotate(inv_rot,sub(p,tracked.position)),1/units);};
			const auto local_rot=[&](quat q){return normalize(multiply(inv_rot,normalize(q)));};
			const auto target_pos=local_pos(desired.position);
			const auto target_rot=local_rot(desired.rotation);
			if(!observed_ || weapon_!=owner.id() || revision_!=owner.rear_revision || assembly_!=assembly ||
				reference_!=reference || now<last_ || now-last_>std::chrono::milliseconds(150))
			{
				offset_=local_pos(initial.position);rot_offset_=local_rot(initial.rotation);
				attachment_=part_hand_attachment::free;error_={};rot_error_={0,0,0,1};observed_=true;
			}
			if(attachment!=attachment_ || (attachment!=part_hand_attachment::free && grasp!=grasp_))
			{
				error_=sub(offset_,target_pos);
				rot_error_=normalize(multiply(rot_offset_,conjugate(target_rot)));
				started_=now;attachment_=attachment;
			}
			const float t=std::clamp(std::chrono::duration<float>(now-started_).count()/seconds,0.f,1.f);
			const float remaining=1.f-t*t*(3.f-2.f*t);
			offset_=add(target_pos,scale(error_,remaining));
			const auto decayed_rot_err=blend_quat({0,0,0,1},rot_error_,remaining);
			rot_offset_=normalize(multiply(decayed_rot_err,target_rot));
			weapon_=owner.id();revision_=owner.rear_revision;assembly_=assembly;reference_=reference;last_=now;grasp_=grasp;
			return {add(tracked.position,rotate(tracked_rot,scale(offset_,units))),
				normalize(multiply(tracked_rot,rot_offset_)),desired.scale};
		}
	};

	// Stack-owned context passed explicitly to pose providers. Apply before a
	// provider freezes loose-item transforms, so hand and ammunition stay joined.
	class part_hand_frame
	{
		std::array<part_hand_transition,2>& motion_;
		const rig& rig_;
		const controller_input::frame& input_;
		const weapons::hold& owner_;
		const std::array<anchor,2>& tracked_;
		const std::array<vec,2>& shoulders_;
		const std::array<vec,3>& axes_;
		std::span<bone> solved_;
		std::array<anchor,2> initial_{};
		std::uint64_t assembly_{};
		controller_input::clock::time_point now_{};
		float units_{};bool active_{};unsigned applied_{};
	public:
		part_hand_frame(std::array<part_hand_transition,2>& motion,const rig& r,const controller_input::frame& input,
			const weapons::hold& owner,const std::array<anchor,2>& tracked,const std::array<vec,2>& shoulders,
			const std::array<vec,3>& axes,std::span<bone> solved,std::uint64_t assembly,
			controller_input::clock::time_point now,float units,bool active) noexcept:
			motion_(motion),rig_(r),input_(input),owner_(owner),tracked_(tracked),shoulders_(shoulders),axes_(axes),
			solved_(solved),assembly_(assembly),now_(now),units_(units),active_(active)
		{for(int h=0;h<2;++h)initial_[h]={solved[r.arms[h].wrist].position,normalize(solved[r.arms[h].wrist].rotation),r.model_scale};}
		void apply(int h,part_hand_attachment attachment) noexcept
		{
			if(h<0 || h>1 || (applied_&(1u<<h)))return;
			applied_|=1u<<h;
			if(owner_.rear==vr::hand(h) || owner_.support==vr::hand(h)) {motion_[h].reset();return;}
			const auto a=rig_.arms[h];
			const anchor old{solved_[a.wrist].position,normalize(solved_[a.wrist].rotation),rig_.model_scale};
			const bool active=active_ && input_.focused && input_.sequence && input_.reference_generation &&
				input_.grip[h].valid && input_.aim[h].valid && now_>=input_.sampled_at &&
				now_-input_.sampled_at<=std::chrono::milliseconds(150);
			const auto desired=motion_[h].update_pose(attachment,tracked_[h],old,initial_[h],owner_,assembly_,
				input_.reference_generation,now_,units_,active,input_.trigger[h].presses);
			const float rot_dot=std::abs(desired.rotation[0]*old.rotation[0]+desired.rotation[1]*old.rotation[1]+
				desired.rotation[2]*old.rotation[2]+desired.rotation[3]*old.rotation[3]);
			if(length(sub(desired.position,old.position))<.00001f && rot_dot>.99999f)return;
			std::array<anchor,2> targets;
			for(int side=0;side<2;++side)targets[side]={solved_[rig_.arms[side].wrist].position,solved_[rig_.arms[side].wrist].rotation};
			targets[h]={desired.position,desired.rotation};
			std::array<bone,256> result{};std::array<bool,2> limited{};
			if(!solve_arms(rig_,solved_,targets,shoulders_,axes_,result,limited))return;
			const auto correction=sub(desired.position,result[a.wrist].position);
			for(int b=0;b<rig_.count;++b)if(!rig_.weapon_bones[b] && descendant(b,a.shoulder,rig_))
			{
				if(descendant(b,a.wrist,rig_))result[b].position=add(result[b].position,correction);
				solved_[b]=result[b];
			}
		}
		void finish() noexcept {for(int h=0;h<2;++h)apply(h,part_hand_attachment::free);}
	};
}
