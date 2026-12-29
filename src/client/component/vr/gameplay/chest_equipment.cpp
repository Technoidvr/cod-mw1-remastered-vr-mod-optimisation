#include <std_include.hpp>
#include "render_origin_rebase.hpp"
#include "weapon_render_pose.hpp"
#include "component/scene_model_record.hpp"
#include "chest_equipment.hpp"
#include "air_support.hpp"
#include "grenade_runtime.hpp"
#include "grenade_policy.hpp"
#include "native_ammunition.hpp"
#include "weapon_carry_runtime.hpp"
#include "native_scripted_control.hpp"
#include "hands/attachment_pose.hpp"
#include <utils/native_memory.hpp>
#include "../engine_stereo_view.hpp"
#include "component/scene_models.hpp"
#include "component/fastfiles.hpp"
#include "component/scheduler.hpp"
#include "component/command.hpp"
#include "component/console.hpp"
#include "game/game.hpp"
#include "game/dvars.hpp"
#include "loader/component_loader.hpp"
#include <utils/hook_validation.hpp>
#include <utils/io.hpp>
#include <mutex>

namespace vr::gameplay::equipment::chest_items
{
	namespace
	{
		using clock=controller_input::clock;
		struct item {std::uint32_t weapon{};game::XModel* model{};vec center{},extent{};int quantity{};grenades::kind type{grenades::kind::count};float scale{1};bool in_hand{};int hand{-1};};
		struct snapshot {std::array<item,4> items{};clock::time_point at{};std::uint64_t reference{};};
		std::mutex mutex;snapshot published,submitted;
		std::array<unsigned short,4> lighting{}; // tactical, lethal, claymore, air_support
		std::atomic_bool alive{true};bool verified{};game::dvar_t* enabled{};
		std::atomic_uint64_t submissions{},placements{};
		bool running() noexcept {return alive && verified && enabled && enabled->current.enabled && weapons::carry::active();}
		bool fresh(const snapshot& s) noexcept {const auto now=clock::now();return s.reference && now>=s.at && now-s.at<=150ms;}
		template<class T> bool read(const void* p,size_t offset,T& value) noexcept
		{return p && utils::native_memory::read_bytes(&value,static_cast<const std::byte*>(p)+offset,sizeof(value));}
		bool finite(vec v,float limit=10000) noexcept {for(float x:v)if(!std::isfinite(x) || std::abs(x)>limit)return false;return true;}
		void sample()
		{
			snapshot next;
			const auto input=controller_input::latest();
			if(running() && input.focused && scripted_control::predicted_allowed() && game::CL_IsCgameInitialized())
			{
				const auto* ps=game::g_entities[0].client;
				std::array<std::byte,0x3bc> bytes{};
				if(ps && utils::native_memory::read_bytes(bytes.data(),ps,bytes.size()))
				{
					const auto tokens=selected_chest_items(bytes);
					for(unsigned i=0;i<tokens.size();++i)
					{
						const auto token=tokens[i];if(!token)continue;
						const auto* definition=game::weapon_defs[token];
						if(!definition || definition->inventoryType!=game::WEAPINVENTORY_OFFHAND)continue;
						const auto ammo=weapons::native_ammunition::observe_carried(ps,token);
						if(!ammo.valid || !show_chest_item(ammo.loaded,ammo.reserve))continue;
						// Native world asset, including its native LODs and materials.
						// No runtime mesh clone or acquisition/throw authority is needed.
						auto* model=definition->worldModel ? definition->worldModel[0]:nullptr;
						const auto type=grenades::classify(definition->szInternalName?definition->szInternalName:"",model && model->name?model->name:"");
						if(grenades::valid(type) && grenades::behaviors[unsigned(type)].chest_model)
						{
							model=definition->projectileModel;
							if(!model || !model->name || std::string_view(model->name)!=grenades::behaviors[unsigned(type)].chest_model)continue;
						}
						if(!model || !model->numBones || !model->numLods || !model->numsurfs || model->numCompositeModels)continue;
						const vec center{model->bounds.midPoint[0],model->bounds.midPoint[1],model->bounds.midPoint[2]};
						const vec extent{model->bounds.halfSize[0],model->bounds.halfSize[1],model->bounds.halfSize[2]};
						if(!finite(center) || !finite(extent) || std::any_of(extent.begin(),extent.end(),[](float x){return x<=0 || x>100;}))continue;
						next.items[i]={token,model,center,extent,ammo.loaded+ammo.reserve,type,1};
					}
					// MWR claymore: action slot (ps+0x1de0 type 1, +0x1df0 weapon), shown on the
					// torso below the grenades until it is the current weapon (+0x38c).
					std::array<std::uint32_t,8> slots{};std::uint32_t current{};
					if(utils::native_memory::read_bytes(slots.data(),reinterpret_cast<const std::byte*>(ps)+0x1de0,sizeof(slots)) &&
						utils::native_memory::read_bytes(&current,reinterpret_cast<const std::byte*>(ps)+0x38c,4))
					{
						const int held_hand = air_support::held_claymore_hand();
						for(unsigned i=0;i<4;++i)
						{
							const auto token=slots[4+i];if(slots[i]!=1 || !token || token>511 || (token==current && held_hand<0))continue;
							const auto* definition=game::weapon_defs[token];
							if(!definition || !definition->szInternalName || std::string_view(definition->szInternalName)!="claymore")continue;
							const auto ammo=weapons::native_ammunition::observe_carried(ps,token);
							auto* model=definition->worldModel ? definition->worldModel[0]:nullptr;
							if(!ammo.valid || !show_chest_item(ammo.loaded,ammo.reserve) || !model || !model->numBones || !model->numLods || !model->numsurfs || model->numCompositeModels)break;
							const vec center{model->bounds.midPoint[0],model->bounds.midPoint[1],model->bounds.midPoint[2]};
							const vec extent{model->bounds.halfSize[0],model->bounds.halfSize[1],model->bounds.halfSize[2]};
							const bool in_hand = (token==current && held_hand>=0 && held_hand<2);
							if(finite(center) && finite(extent))next.items[2]={token,model,center,extent,ammo.loaded+ammo.reserve,grenades::kind::count,1,in_hand,in_hand?held_hand:-1};
							break;
						}
						// MWR air support laser designator (Safehouse / Village Assault): vest slot on right upper chest.
						const int held_des = air_support::held_designator_hand();
						for(unsigned i=0;i<4;++i)
						{
							const auto token=slots[4+i];if(slots[i]!=1 || !token || token>511)continue;
							const auto* definition=game::weapon_defs[token];
							if(!definition || !definition->szInternalName || std::string_view(definition->szInternalName)!="cobra_air_support")continue;
							auto* model=definition->worldModel ? definition->worldModel[0]:nullptr;
							if(!model && definition->gunModel)model=definition->gunModel[0];
							if(!model || !model->numBones || !model->numLods || !model->numsurfs || model->numCompositeModels)break;
							const vec center{model->bounds.midPoint[0],model->bounds.midPoint[1],model->bounds.midPoint[2]};
							const vec extent{model->bounds.halfSize[0],model->bounds.halfSize[1],model->bounds.halfSize[2]};
							const bool in_hand=(held_des>=0 && held_des<2);
							if(finite(center) && finite(extent))next.items[3]={token,model,center,extent,1,grenades::kind::count,1,in_hand,in_hand?held_des:-1};
							break;
						}
					}
					next.reference=input.reference_generation;next.at=input.sampled_at;
				}
			}
			const std::lock_guard lock(mutex);published=next;
		}
		void submit()
		{
			if(!running() || !scripted_control::predicted_allowed() || !sequences::chest_equipment_visible())return;
			snapshot s;{const std::lock_guard lock(mutex);s=published;}
			if(!fresh(s))return;
			head_pose_bridge::spatial_frame body;if(!head_pose_bridge::get_spatial_frame(body) || body.generation!=s.reference)return;
			const auto now=clock::now();if(now<body.captured_at || now-body.captured_at>150ms)return;
			const auto chest=locate_chest(body);if(!chest.valid)return;
			const auto live_input=controller_input::latest_interaction();
			for(unsigned i=0;i<2;++i)s.items[i].scale=grenades::stowed_scale(s.items[i].type,s.items[i].extent,body.units_per_meter);
			{const std::lock_guard lock(mutex);submitted=s;}
			for(unsigned i=0;i<s.items.size();++i)
			{
				const auto& item=s.items[i];if(!item.model || item.quantity<=0 || (i<2 && grenades::occupies_slot(i)))continue;
				anchor world{};
				const int live_des = (i==3) ? air_support::held_designator_hand() : -1;
				const bool held_now = (i==3) ? (live_des>=0 && live_des<2) : (i==2 && item.in_hand && item.hand>=0 && item.hand<2);
				const int held_hand_now = (i==3) ? live_des : item.hand;
				if(held_now)
				{
					head_pose_bridge::world_pose hand_world{};
					if(!live_input.grip[held_hand_now].valid || !head_pose_bridge::tracking_to_world(body,live_input.grip[held_hand_now].tracking,hand_world))continue;
					// Convert row-major forward/left/up basis to quaternion (column-major columns = axis[0..2]).
					const auto& m=hand_world.axis;
					const float m00=m[0][0],m01=m[1][0],m02=m[2][0];
					const float m10=m[0][1],m11=m[1][1],m12=m[2][1];
					const float m20=m[0][2],m21=m[1][2],m22=m[2][2];
					const float trace=m00+m11+m22;
					quat q{0,0,0,1};
					if(trace>0.f){const float qs=std::sqrt(trace+1.f)*2.f;q={(m21-m12)/qs,(m02-m20)/qs,(m10-m01)/qs,.25f*qs};}
					else if(m00>m11 && m00>m22){const float qs=std::sqrt(1.f+m00-m11-m22)*2.f;q={.25f*qs,(m01+m10)/qs,(m02+m20)/qs,(m21-m12)/qs};}
					else if(m11>m22){const float qs=std::sqrt(1.f+m11-m00-m22)*2.f;q={(m01+m10)/qs,.25f*qs,(m12+m21)/qs,(m02-m20)/qs};}
					else{const float qs=std::sqrt(1.f+m22-m00-m11)*2.f;q={(m02+m20)/qs,(m12+m21)/qs,.25f*qs,(m10-m01)/qs};}
					if(i==2)
					{
						// Rotate claymore so its curved front face aims forward and offset it
						// slightly forward/up so the palm grips the lower rear housing naturally.
						world.rotation=normalize(multiply(q,quat{0,0,-0.70710678f,0.70710678f}));
						const auto base=add(hand_world.position,add(scale(hand_world.axis[0],0.055f*body.units_per_meter),scale(hand_world.axis[2],0.035f*body.units_per_meter)));
						world.position=sub(base,rotate(world.rotation,item.center));
					}
					else
					{
						// Hold the radio handset vertically (verified across all 3 prior live poses:
						// antenna up, keypad facing the player).
						const quat q_radio{0.70710678f, 0.f, 0.70710678f, 0.f};
						world.rotation=normalize(multiply(q,q_radio));
						const float u=body.units_per_meter;
						const auto base=add(
							sub(hand_world.position,scale(hand_world.axis[1],0.04f*u)),
							add(scale(hand_world.axis[0],0.06f*u),scale(hand_world.axis[2],-0.07f*u)));
						world.position=sub(base,rotate(world.rotation,item.center));
					}
				}
				else world=i==2?stowed_claymore(body,chest,item.center):i==3?stowed_air_support(body,chest,item.center):stowed_chest_item(chest,item_slots[i],scale(item.center,item.scale));
				game::GfxScaledPlacement placement{};placement.scale=item.scale;
				std::copy(world.position.begin(),world.position.end(),placement.base.origin);
				std::copy(world.rotation.begin(),world.rotation.end(),placement.base.quat);
				float color[4]{1,1,1,1};scene_models::submit(item.model,&placement,scene_models::no_cast_shadow,&lighting[i],color,color,color,8.f,
					held_now?scene_models::visibility::held_item:scene_models::visibility::native);++submissions;
			}
		}
		scene_models::placement_result prepare(const scene_models::preparation& p,const void* entry,game::GfxPlacement& current,game::GfxPlacement& previous) noexcept
		{
			using result=scene_models::placement_result;std::uintptr_t handle{};
			if(!scene_models::native_entry::lighting(entry,handle))return result::unchanged;
			unsigned index=4;for(unsigned i=0;i<4;++i)if(handle==reinterpret_cast<std::uintptr_t>(&lighting[i]))index=i;
			if(index==4)return result::unchanged;
			if(!sequences::chest_equipment_visible())return result::omit;
			snapshot s,live;{const std::lock_guard lock(mutex);s=submitted;live=published;}
			const auto& item=s.items[index];game::XModel* model{};
			if((index<2 && grenades::occupies_slot(index)) || !running() || !fresh(s) || !fresh(live) || s.reference!=live.reference || !item.model ||
				item.weapon!=live.items[index].weapon || item.model!=live.items[index].model || live.items[index].quantity<=0 ||
				!scene_models::native_entry::model(entry,model) || model!=item.model)return result::omit;
			// MWR: no render-time skeleton record; follow the arm's current placement origin.
			if(!weapon_render_pose::available())return render_origin_rebase::apply(p.record,current,previous);
			std::array<float,12> camera{};vec origin{};hands::attachments::solved pose;
			if(!read(p.record,engine_stereo_view::h2_view_origin_offset,camera) ||
				!hands::attachments::for_record(p.record,camera,pose) || pose.reference!=s.reference)return result::retain;
			if(!read(p.record,engine_stereo_view::h2_current_model_placement_origin_offset,origin) || !finite(origin,1e7f))return result::omit;
			const auto body=hands::attachments::body_frame(pose,origin);
			const auto chest=locate_chest(body);if(!chest.valid)return result::omit;
			const auto world=index==2?stowed_claymore(body,chest,item.center):index==3?stowed_air_support(body,chest,item.center):stowed_chest_item(chest,item_slots[index],scale(item.center,item.scale));
			std::copy(world.position.begin(),world.position.end(),current.origin);std::copy(world.rotation.begin(),world.rotation.end(),current.quat);
			previous=current;++placements;return result::replace;
		}
		void retire(){const std::lock_guard lock(mutex);published={};submitted={};}
	}
	class component final:public component_interface
	{
		void post_unpack() override
		{
			static_assert(offsetof(game::WeaponDef, worldModel) == 0x3e0);
			static_assert(offsetof(game::WeaponDef, inventoryType) == 0x550);
			constexpr std::uint8_t primary[]{0x8b,0x9e,0xb4,0x03,0,0},secondary[]{0x8b,0x9e,0xb8,0x03,0,0};
			constexpr std::uint8_t mask[]{255,255,255,255,255,255};
			// MWR: offhand slots witnessed live (ps+0x380 current, +0x384 primary,
			// +0x388 secondary); getcurrentoffhand (0x140291C00) tests +0x380.
			constexpr std::uint8_t current[]{0xf7,0x80,0x80,0x03,0,0};
			(void)primary;(void)secondary;
			verified=bool(utils::hook_validation::verify_masked_bytes(reinterpret_cast<void*>(0x140291C48),{current,mask,sizeof(current)}));
			enabled=dvars::register_bool("vr_chestEquipment",true,game::DVAR_FLAG_SAVED,"Display native tactical and lethal equipment on the chest");
			scheduler::loop(sample,scheduler::pipeline::server,16ms);
			scene_models::on_submit(submit);scene_models::on_prepare_placement(prepare);fastfiles::on_pre_unload(retire);
			command::add("vr_chestEquipment_status",[] {
				snapshot s;{const std::lock_guard lock(mutex);s=published;}
				std::string report=std::format("[VR chest equipment] enabled={} verified={} submissions={} prepared={} order=knife,tactical,lethal interactive=knife_and_grenades\n",running(),verified,submissions.load(),placements.load());
				for(unsigned i=0;i<4;++i)report+=std::format("slot={} weapon={} quantity={} visible={}\n",i==0?"tactical":i==1?"lethal":i==2?"claymore":"air_support",s.items[i].weapon,s.items[i].quantity,s.items[i].model!=nullptr);
				console::print_text(console::con_type_info,report);scheduler::once([report]{utils::io::write_file("minidumps/overlord-chest-equipment.txt",report);},scheduler::pipeline::async);
			});
		}
		void pre_destroy() override {alive=false;retire();}
	};
}
REGISTER_COMPONENT(vr::gameplay::equipment::chest_items::component)
