#include <std_include.hpp>
#include "settings.hpp"
#include "first_person_size.hpp"

#include "loader/component_loader.hpp"

#include "diagnostics.hpp"
#include "diagnostics/renderer_evidence.hpp"
#include "diagnostics/support_bundle.hpp"
#include "debug_options.hpp"
#include "handedness.hpp"
#include "desktop_mirror.hpp"
#include "desktop_mirror_layout.hpp"
#include "engine_backend_probe.hpp"
#include "engine_scene_resolution.hpp"
#include "engine_stereo_binding.hpp"
#include "engine_stereo_backend_target.hpp"
#include "engine_stereo_backend_view.hpp"
#include "engine_stereo_bridge.hpp"
#include "engine_stereo_draw_indexed.hpp"
#include "engine_stereo_eye_resources.hpp"
#include "engine_stereo_execution.hpp"
#include "engine_stereo_output_merger.hpp"
#include "engine_stereo_owner_pass.hpp"
#include "engine_stereo_probe.hpp"
#include "engine_stereo_resource_ops.hpp"
#include "engine_stereo_renderer.hpp"
#include "engine_stereo_tessellation_view.hpp"
#include "engine_view_probe.hpp"
#include "head_pose_bridge.hpp"
#include "hidden_area_mask.hpp"
#include "native_menu.hpp"
#include "render_tuning.hpp"
#include "vr_runtime.hpp"

#include "component/command.hpp"
#include "component/console.hpp"
#include "component/d3d11.hpp"
#include "component/scheduler.hpp"
#include "game/dvars.hpp"
#include "loader/target_identity.hpp"
#include "utils/hook_validation.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <thread>
#include <utility>

namespace vr
{
	namespace
	{
		std::atomic_bool alive{false};
		std::atomic_bool accepting_work{false};
		std::atomic_bool shutdown_started{false};
		std::atomic_bool callbacks_finalized{false};
		game::dvar_t* vr_enable{};
		game::dvar_t* camera_bob{};
		game::dvar_t* vr_engine_probe{};
		game::dvar_t* vr_engine_probe_trace{};
		game::dvar_t* vr_head_tracking{};
		game::dvar_t* vr_world_scale{};
		game::dvar_t* vr_first_person_scale{};
		game::dvar_t* vr_hand_scale{};
		game::dvar_t* vr_engine_swap_eyes{};
		game::dvar_t* vr_desktop_fov{};
		game::dvar_t* vr_render_scale{};
		game::dvar_t* vr_sharpening{};
		game::dvar_t* vr_hidden_area_mesh{};
		game::dvar_t* vr_tight_culling{};
		game::dvar_t* vr_fix_umbra_culling{};
		game::dvar_t* vr_alternate_eye{};
		game::dvar_t* vr_fsr{};
		game::dvar_t* vr_lod_scale{};
		game::dvar_t* vr_lod_bias{};
		game::dvar_t* vr_adaptive_lod{};

		void apply_vr_lod_tuning() noexcept
		{
			// Enforce native LOD 1.0 (matches v0.9.0) even for users with stale
			// vr_lodScale / vr_adaptiveLod / r_lodScale* saved in config.cfg.
			if (vr_lod_scale && std::abs(vr_lod_scale->current.value - 1.0f) > 0.001f)
			{
				vr_lod_scale->current.value = 1.0f;
				vr_lod_scale->latched.value = 1.0f;
			}
			if (vr_adaptive_lod && vr_adaptive_lod->current.enabled)
			{
				vr_adaptive_lod->current.enabled = false;
				vr_adaptive_lod->latched.enabled = false;
			}
			render_tuning::lod_scale.store(1.0f, std::memory_order_relaxed);
			render_tuning::adaptive_lod.store(false, std::memory_order_relaxed);

			static game::dvar_t* r_lod_rigid = nullptr;
			static game::dvar_t* r_lod_skinned = nullptr;
			if (!r_lod_rigid) r_lod_rigid = game::Dvar_FindVar("r_lodScaleRigid");
			if (!r_lod_skinned) r_lod_skinned = game::Dvar_FindVar("r_lodScaleSkinned");
			if (r_lod_rigid && r_lod_rigid->type == game::dvar_type::value &&
				std::abs(r_lod_rigid->current.value - 1.0f) > 0.001f)
			{
				const float clamped = std::clamp(1.0f, r_lod_rigid->domain.value.min, r_lod_rigid->domain.value.max);
				r_lod_rigid->current.value = clamped;
				r_lod_rigid->latched.value = clamped;
			}
			if (r_lod_skinned && r_lod_skinned->type == game::dvar_type::value &&
				std::abs(r_lod_skinned->current.value - 1.0f) > 0.001f)
			{
				const float clamped = std::clamp(1.0f, r_lod_skinned->domain.value.min, r_lod_skinned->domain.value.max);
				r_lod_skinned->current.value = clamped;
				r_lod_skinned->latched.value = clamped;
			}
			static game::dvar_t* r_lod_bias_rigid = nullptr;
			static game::dvar_t* r_lod_bias_skinned = nullptr;
			if (!r_lod_bias_rigid) r_lod_bias_rigid = game::Dvar_FindVar("r_lodBiasRigid");
			if (!r_lod_bias_skinned) r_lod_bias_skinned = game::Dvar_FindVar("r_lodBiasSkinned");
			const float target_bias = vr_lod_bias ? vr_lod_bias->current.value : -250.0f;
			for (auto* dvar : {r_lod_bias_rigid, r_lod_bias_skinned})
			{
				if (dvar && dvar->type == game::dvar_type::value)
				{
					const float clamped = std::clamp(target_bias, dvar->domain.value.min, dvar->domain.value.max);
					if (std::abs(dvar->current.value - clamped) > 0.01f)
					{
						dvar->current.value = clamped;
						dvar->latched.value = clamped;
					}
				}
			}
		}

		std::mutex listener_mutex;
		std::atomic_bool soft_freeze_reported{false};
		std::atomic_bool stall_watchdog_stop{false};
		std::thread stall_watchdog;
		d3d11::listener_token device_created_token{};
		d3d11::listener_token device_destroying_token{};
		d3d11::listener_token present_pre_token{};
		d3d11::listener_token present_post_token{};
		d3d11::listener_token resize_before_token{};
		void finalize_component_shutdown_if_ready() noexcept;

		bool is_alive() noexcept
		{
			return alive.load(std::memory_order_acquire);
		}

		bool is_accepting_work() noexcept
		{
			return accepting_work.load(std::memory_order_acquire);
		}

		HMODULE winmm_module{};
		std::atomic_bool timer_period_enabled{false};

		// MWR: only the 1 ms timer resolution is kept from OptiLord. Raising the
		// process class and the Present/frontend threads can starve DXVK's own
		// Vulkan worker threads (and the game's job workers they wait on),
		// producing >150 ms hitches that also disarmed stick locomotion.
		void enable_vr_scheduler_precision() noexcept
		{
			if (!winmm_module) winmm_module = LoadLibraryW(L"winmm.dll");
			if (winmm_module)
			{
				using time_period_fn = UINT(WINAPI*)(UINT);
				if (const auto begin_period = reinterpret_cast<time_period_fn>(
					GetProcAddress(winmm_module, "timeBeginPeriod")))
				{
					if (begin_period(1) == 0)
						timer_period_enabled.store(true, std::memory_order_release);
				}
			}
		}

		void disable_vr_scheduler_precision() noexcept
		{
			if (timer_period_enabled.exchange(false, std::memory_order_acq_rel) && winmm_module)
			{
				using time_period_fn = UINT(WINAPI*)(UINT);
				if (const auto end_period = reinterpret_cast<time_period_fn>(
					GetProcAddress(winmm_module, "timeEndPeriod")))
				{
					end_period(1);
				}
			}
			if (winmm_module)
			{
				FreeLibrary(winmm_module);
				winmm_module = nullptr;
			}
		}



		void post_clear_depth_hidden_area(ID3D11DeviceContext* const context,
			ID3D11DepthStencilView* const view, const UINT flags, const FLOAT depth) noexcept
		{
			if ((flags & D3D11_CLEAR_DEPTH) == 0 || depth != 0.0f) return;
			if (!vr::render_tuning::hidden_area_mesh.load(std::memory_order_relaxed)) return;
			const auto eye = vr::engine_stereo_eye_resources::current_isolated_eye(context);
			if (eye >= 2) return;
			const auto extent = vr::engine_scene_resolution::get_report().requested;
			if (extent.width == 0 || extent.height == 0) return;
			(void)vr::hidden_area_mask::stamp_eye_depth(context, view, eye, extent.width, extent.height);
		}

		void on_device_created(const d3d11::device_snapshot& graphics)
		{
			if (!is_accepting_work()) return;
			engine_backend_probe::set_device_generation(graphics.generation);
			const auto output_merger_installed =
				engine_stereo_output_merger::install(graphics.context.Get(),
					graphics.generation);
			if (!output_merger_installed)
			{
				console::error("[VR] D3D11 output-merger observation hook was not installed; "
					"native stereo target evidence remains hard-unarmed\n");
			}
			const auto resource_ops_installed =
				engine_stereo_resource_ops::install(graphics.context.Get(),
					graphics.generation);
			if (!resource_ops_installed)
			{
				console::error("[VR] D3D11 resource-operation census hooks were not "
					"installed; intermediate-target isolation evidence remains hard-unarmed\n");
			}
			const auto draw_indexed_installed =
				engine_stereo_draw_indexed::install(graphics.context.Get(),
					graphics.generation);
			if (!draw_indexed_installed)
			{
				console::error("[VR] D3D11 DrawIndexed observation hook was not installed; "
					"backend replayability evidence remains hard-unarmed\n");
			}
			const auto eye_resources_installed = output_merger_installed &&
				resource_ops_installed && draw_indexed_installed &&
				engine_stereo_eye_resources::install(graphics.context.Get(),
					graphics.generation);
			if (!eye_resources_installed)
			{
				console::error("[VR] target-91 eye-local resource hooks were not installed; "
					"native stereo pairs will remain fail-closed\n");
			}
			if (output_merger_installed && eye_resources_installed)
			{
				engine_stereo_output_merger::set_post_clear_depth_hook(&post_clear_depth_hidden_area);
			}
			auto* const execution_context = output_merger_installed &&
				draw_indexed_installed ? graphics.context.Get() : nullptr;
			const auto execution_installed = engine_stereo_execution::install(
				execution_context, graphics.generation);
			if (!execution_installed)
			{
				console::error("[VR] full-frame D3D11 execution census hooks were not "
					"installed; scene execution evidence remains hard-unarmed\n");
			}
			// Runtime initialization remains deferred to Present-pre.
		}

		void on_device_destroying(const d3d11::device_snapshot& graphics)
		{
			// Preserve the eye-local COM graph until any synchronous owner hook has
			// returned, before its shared output-merger/resource-op dependencies are
			// invalidated below.
			engine_stereo_eye_resources::invalidate_device(graphics.context.Get(),
				graphics.generation);
			if (!is_accepting_work())
			{
				return;
			}

			engine_stereo_probe::record_device_destroying(graphics.generation);
			engine_stereo_resource_ops::invalidate_device(graphics.context.Get(),
				graphics.generation);
			engine_stereo_execution::invalidate_device(graphics.context.Get(),
				graphics.generation);
			engine_stereo_owner_pass::invalidate_device(graphics.context.Get(),
				graphics.generation);
			engine_stereo_output_merger::set_post_clear_depth_hook(nullptr);
			hidden_area_mask::invalidate_device();
			engine_stereo_output_merger::invalidate_device(graphics.context.Get(),
				graphics.generation);
			engine_stereo_draw_indexed::invalidate_device(graphics.context.Get(),
				graphics.generation);
			engine_backend_probe::set_device_generation(0);
			engine_stereo_bridge::invalidate_views();
			head_pose_bridge::invalidate_pose();
			runtime::get().on_device_destroying(graphics);
		}

		void on_present_pre(const d3d11::present_event& event)
		{
			if (!is_accepting_work())
			{
				return;
			}


			// Keep continuous observation alive independently of the one-shot evidence.
			// The unchanged-entry path only reads the vtable and atomic owner identity.
			if (event.graphics)
				(void)engine_stereo_draw_indexed::install(event.graphics.context.Get(),
					event.graphics.generation);
			engine_stereo_owner_pass::on_present_pre(event);
			engine_stereo_execution::on_present_pre(event.frame_index,
				event.graphics.generation, GetCurrentThreadId());
			engine_stereo_backend_target::on_present_pre(event.frame_index,
				event.graphics.generation, GetCurrentThreadId());
			diagnostics::record_present_pre(event);
			engine_stereo_probe::record_present(event.frame_index, event.graphics.generation);
			auto& vr_runtime = runtime::get();
			vr_runtime.capture_present(event);
			vr_runtime.on_present(event);
			d3d11::detail::set_vr_present_paced(vr_runtime.is_session_running());
		}

		void on_present_post(const d3d11::present_event& event, const HRESULT result)
		{
			if (is_alive())
			{
				engine_stereo_backend_target::on_present_post(event.frame_index,
					event.graphics.generation, GetCurrentThreadId(), result);
				diagnostics::record_present_post(event, result);
				engine_backend_probe::record_present_result(event.graphics.generation,
					event.frame_index, result);
				auto& vr_runtime = runtime::get();
				vr_runtime.on_present_post(event, result);
				d3d11::detail::set_vr_present_paced(vr_runtime.is_session_running());
				engine_stereo_execution::on_present_post(event.frame_index,
					event.graphics.generation, GetCurrentThreadId(), result);
				finalize_component_shutdown_if_ready();
			}
		}

		void on_resize_before(const d3d11::resize_event& event)
		{
			if (is_accepting_work())
			{
				diagnostics::record_resize_before(event);
				engine_stereo_probe::record_resize();
				runtime::get().on_resize_before(event);
			}
		}

		void on_renderer_frame()
		{
			if (is_accepting_work())
			{
				diagnostics::record_renderer_frame();
				if (vr_sharpening)
					render_tuning::sharpening.store(vr_sharpening->current.value, std::memory_order_relaxed);
				if (vr_hidden_area_mesh)
					render_tuning::hidden_area_mesh.store(vr_hidden_area_mesh->current.enabled, std::memory_order_relaxed);
				if (vr_tight_culling)
				{
					vr_tight_culling->current.enabled = false;
					vr_tight_culling->latched.enabled = false;
				}
				render_tuning::tight_culling.store(false, std::memory_order_relaxed);
				if (vr_alternate_eye)
					render_tuning::alternate_eye.store(vr_alternate_eye->current.enabled, std::memory_order_relaxed);
				if (vr_fsr)
					render_tuning::fsr.store(vr_fsr->current.enabled, std::memory_order_relaxed);
				apply_vr_lod_tuning();
			}
		}


		void monitor_present_progress()
		{
			const auto graphics = d3d11::get_graphics_status();
			if (!graphics.present_active || graphics.present_started == std::chrono::steady_clock::time_point{})
			{
				soft_freeze_reported.store(false, std::memory_order_release);
				return;
			}

			const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - graphics.present_started);
			if (age < std::chrono::seconds(5))
			{
				return;
			}

			const auto confirmed = d3d11::get_graphics_status();
			if (!confirmed.present_active || confirmed.generation != graphics.generation ||
				confirmed.present_thread_id != graphics.present_thread_id ||
				confirmed.last_present_frame_index != graphics.last_present_frame_index ||
				confirmed.present_started != graphics.present_started ||
				soft_freeze_reported.exchange(true, std::memory_order_acq_rel))
			{
				return;
			}

			const auto confirmed_age = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - confirmed.present_started);
			diagnostics::write_soft_freeze_report(confirmed, confirmed_age);
		}

		using terminal_status_signature = std::array<std::uint64_t, 320>;
		static_assert(128 + 5 * engine_stereo_execution::api_count <=
			terminal_status_signature{}.size());

		[[nodiscard]] terminal_status_signature get_terminal_status_signature(
			bool& any_terminal) noexcept
		{
			terminal_status_signature signature{};
			std::size_t field{};
			const auto backend_target_frame =
				engine_stereo_backend_target::get_frame_status();
			const bool backend_target_frame_terminal =
				backend_target_frame.state ==
					engine_stereo_backend_target::gate_state::complete ||
				backend_target_frame.state ==
					engine_stereo_backend_target::gate_state::failed;
			signature[field++] = backend_target_frame_terminal;
			if (backend_target_frame_terminal)
			{
				signature[field++] = static_cast<std::uint64_t>(backend_target_frame.state);
				signature[field++] = backend_target_frame.attempts;
				signature[field++] = backend_target_frame.completions;
				signature[field++] = backend_target_frame.failures;
				signature[field++] = backend_target_frame.select_calls;
				signature[field++] = backend_target_frame.invalid_observations;
				signature[field++] = backend_target_frame.application_mismatches;
				signature[field++] = backend_target_frame.entry_mutations;
				signature[field++] = backend_target_frame.route_overflows;
				signature[field++] = backend_target_frame.device_generation_mismatches;
				signature[field++] = backend_target_frame.view_copy_events;
				signature[field++] = backend_target_frame.start_publication_sequence;
				signature[field++] = backend_target_frame.start_record;
				signature[field++] = backend_target_frame.start_present_post_frame;
				signature[field++] = backend_target_frame.start_present_post_thread_id;
				signature[field++] = backend_target_frame.end_present_pre_frame;
				signature[field++] = backend_target_frame.device_generation;
				signature[field++] = backend_target_frame.boundary_thread_id;
				signature[field++] = backend_target_frame.active_writers;
				signature[field++] = backend_target_frame.maximum_active_writers;
				signature[field++] = backend_target_frame.unique_targets;
			}

			const auto output_merger = engine_stereo_output_merger::get_status();
			const bool output_merger_terminal =
				output_merger.state == engine_stereo_output_merger::gate_state::complete ||
				output_merger.state == engine_stereo_output_merger::gate_state::failed;
			signature[field++] = output_merger_terminal;
			if (output_merger_terminal)
			{
				signature[field++] = static_cast<std::uint64_t>(output_merger.state);
				signature[field++] = output_merger.hook_installed;
				signature[field++] = output_merger.extended_hooks_installed;
				signature[field++] = output_merger.hook_target;
				signature[field++] = output_merger.unordered_access_hook_target;
				signature[field++] = output_merger.clear_state_hook_target;
				signature[field++] = output_merger.expected_context;
				signature[field++] = output_merger.device_generation;
				signature[field++] = output_merger.hook_failures;
				signature[field++] = output_merger.attempts;
				signature[field++] = output_merger.completions;
				signature[field++] = output_merger.failures;
				signature[field++] = output_merger.bind_calls;
				signature[field++] = output_merger.nonnull_bind_calls;
				signature[field++] = output_merger.context_mismatches;
				signature[field++] = output_merger.thread_mismatches;
				signature[field++] = output_merger.query_failures;
				signature[field++] = output_merger.overflows;
				signature[field++] = output_merger.metadata_queries;
				signature[field++] = output_merger.unordered_access_calls;
				signature[field++] = output_merger.clear_state_calls;
				signature[field++] = output_merger.binding_invalidations;
				signature[field++] = output_merger.latest_publication_sequence;
				signature[field++] = output_merger.latest_record;
			}

			const auto draw_indexed = engine_stereo_draw_indexed::get_status();
			const bool draw_indexed_terminal =
				draw_indexed.state == engine_stereo_draw_indexed::gate_state::complete ||
				draw_indexed.state == engine_stereo_draw_indexed::gate_state::failed;
			signature[field++] = draw_indexed_terminal;
			if (draw_indexed_terminal)
			{
				signature[field++] = static_cast<std::uint64_t>(draw_indexed.state);
				signature[field++] = draw_indexed.hook_installed;
				signature[field++] = draw_indexed.hook_target;
				signature[field++] = draw_indexed.expected_context;
				signature[field++] = draw_indexed.device_generation;
				signature[field++] = draw_indexed.hook_failures;
				signature[field++] = draw_indexed.attempts;
				signature[field++] = draw_indexed.completions;
				signature[field++] = draw_indexed.failures;
				signature[field++] = draw_indexed.draw_calls;
				signature[field++] = draw_indexed.context_mismatches;
				signature[field++] = draw_indexed.thread_mismatches;
				signature[field++] = draw_indexed.invalid_arguments;
				signature[field++] = draw_indexed.overflows;
				signature[field++] = draw_indexed.latest_publication_sequence;
				signature[field++] = draw_indexed.latest_record;
			}

			const auto execution = engine_stereo_execution::get_status();
			const bool execution_terminal =
				execution.state == engine_stereo_execution::gate_state::complete ||
				execution.state == engine_stereo_execution::gate_state::failed;
			signature[field++] = execution_terminal;
			if (execution_terminal)
			{
				// report_ready is a lazy control-plane cache flag set by the evidence
				// read itself, not part of the immutable execution result. Persistence
				// success is proven separately by terminal_evidence_written.
				signature[field++] = static_cast<std::uint64_t>(execution.state);
				signature[field++] = static_cast<std::uint64_t>(execution.error);
				signature[field++] = execution.hooks_installed;
				signature[field++] = execution.draw_indexed_forwarding_external;
				signature[field++] = execution.targets_distinct;
				signature[field++] = execution.installation_permanently_failed;
				signature[field++] = execution.deferred_context_probe_attempted;
				signature[field++] = execution.deferred_context_probe_succeeded;
				signature[field++] = execution.deferred_execution_opaque;
				signature[field++] = execution.identity_truncated;
				signature[field++] = execution.installed_hook_count;
				for (const auto target : execution.hook_targets)
				{
					signature[field++] = target;
				}
				signature[field++] = execution.output_merger_target;
				signature[field++] = execution.output_merger_unordered_access_target;
				signature[field++] = execution.clear_state_target;
				for (const auto matches : execution.deferred_target_matches)
				{
					signature[field++] = matches;
				}
				signature[field++] = execution.deferred_output_merger_target_matches;
				signature[field++] = execution.expected_context;
				signature[field++] = execution.device_generation;
				signature[field++] = execution.hook_failures;
				signature[field++] = execution.attempts;
				signature[field++] = execution.completions;
				signature[field++] = execution.failures;
				signature[field++] = execution.event_reservations;
				signature[field++] = execution.recorded_events;
				signature[field++] = execution.classifier_events;
				signature[field++] = execution.frame_events;
				signature[field++] = execution.overflows;
				signature[field++] = execution.foreign_context_events;
				signature[field++] = execution.expected_context_frame_events;
				signature[field++] = execution.backend_scoped_events;
				signature[field++] = execution.backend_scoped_frame_events;
				signature[field++] = execution.backend_unscoped_frame_events;
				signature[field++] = execution.backend_thread_mismatches;
				signature[field++] = execution.distinct_backend_records;
				signature[field++] = execution.scene_owner_scoped_events;
				signature[field++] = execution.scene_owner_scoped_frame_events;
				signature[field++] = execution.scene_owner_unscoped_frame_events;
				signature[field++] = execution.scene_owner_thread_mismatches;
				signature[field++] = execution.distinct_scene_owner_records;
				signature[field++] = execution.call_stack_samples;
				signature[field++] = execution.call_stack_capture_failures;
				signature[field++] = execution.call_stack_key_overflows;
				signature[field++] = execution.admission_collisions;
				signature[field++] = execution.classifier_thread_mismatches;
				signature[field++] = execution.active_writers;
				signature[field++] = execution.maximum_active_writers;
				signature[field++] = execution.distinct_contexts;
				signature[field++] = execution.distinct_threads;
				signature[field++] = execution.draw_indexed_forwarded_calls;
				signature[field++] = execution.opaque_execute_command_lists;
				for (const auto count : execution.per_api)
				{
					signature[field++] = count;
				}
				for (const auto count : execution.classifier_per_api)
				{
					signature[field++] = count;
				}
				for (const auto count : execution.frame_per_api)
				{
					signature[field++] = count;
				}
				signature[field++] = execution.classifier_record;
				signature[field++] = execution.classifier_record_type;
				signature[field++] = execution.classifier_thread_id;
				signature[field++] = execution.classifier_begin_qpc;
				signature[field++] = execution.classifier_end_qpc;
				signature[field++] = execution.frame_start_present_post;
				signature[field++] = execution.frame_end_present_pre;
				signature[field++] = execution.frame_end_present_post;
				signature[field++] = static_cast<std::uint32_t>(
					execution.frame_present_result);
				signature[field++] = execution.frame_start_thread_id;
				signature[field++] = execution.frame_end_thread_id;
			}

			any_terminal = backend_target_frame_terminal && output_merger_terminal &&
				draw_indexed_terminal && execution_terminal;
			return signature;
		}

		void checkpoint_terminal_status_snapshot(terminal_status_signature& persisted,
			bool& has_persisted, const terminal_status_signature& before,
			const bool before_terminal, const terminal_status_signature& after,
			const bool after_terminal, const bool terminal_artifacts_written,
			const bool live_trace_written,
			const bool status_snapshot_written) noexcept
		{
			// A transition during status/evidence I/O is deliberately deferred to the
			// next watchdog round. Never authorize close from mixed pre-terminal,
			// terminal, or still-publishing snapshots.
			if (!before_terminal || !after_terminal || before != after || has_persisted)
			{
				return;
			}
			if (terminal_artifacts_written && live_trace_written &&
				status_snapshot_written)
			{
				persisted = before;
				has_persisted = true;
				console::info("[VR] terminal evidence, live trace, and vr_status snapshot "
					"were written; game and HMD may now be closed\n");
			}
		}

		void monitor_scene_hook_stall()
		{
			std::uint64_t reported_scene_sequence{};
			std::uint64_t reported_interop_sequence{};
			std::uint64_t reported_backend_sequence{};
			std::uint64_t last_live_trace_tick{};
			terminal_status_signature persisted_terminal_status{};
			bool has_persisted_terminal_status{};
			while (!stall_watchdog_stop.load(std::memory_order_acquire))
			{
				const auto scene = diagnostics::get_scene_hook_watchdog_status();
				if (scene.depth != 0 && scene.sequence != reported_scene_sequence)
				{
					const auto now = GetTickCount64();
					const auto age = now >= scene.entered_tick
						? std::chrono::milliseconds(now - scene.entered_tick)
						: std::chrono::milliseconds{};
					if (age >= std::chrono::seconds(5))
					{
						const auto confirmed = diagnostics::get_scene_hook_watchdog_status();
						if (confirmed.sequence == scene.sequence && confirmed.depth == scene.depth &&
							confirmed.entered_tick == scene.entered_tick)
						{
							reported_scene_sequence = scene.sequence;
							diagnostics::write_scene_hook_stall_report(
								d3d11::get_graphics_status(), confirmed, age);
						}
					}
				}

				const auto interop = diagnostics::get_gpu_interop_watchdog_status();
				if (interop.depth != 0 && interop.sequence != reported_interop_sequence)
				{
					const auto now = GetTickCount64();
					const auto age = now >= interop.entered_tick
						? std::chrono::milliseconds(now - interop.entered_tick)
						: std::chrono::milliseconds{};
					if (age >= std::chrono::seconds(1))
					{
						const auto confirmed = diagnostics::get_gpu_interop_watchdog_status();
						if (confirmed.sequence == interop.sequence && confirmed.depth == interop.depth &&
							confirmed.entered_tick == interop.entered_tick &&
							confirmed.source == interop.source &&
							confirmed.destination == interop.destination)
						{
							reported_interop_sequence = interop.sequence;
							diagnostics::write_gpu_interop_stall_report(
								d3d11::get_graphics_status(), confirmed, age);
						}
					}
				}

				const auto backend = engine_backend_probe::get_backend_watchdog_status();
				if (backend.depth != 0 && backend.sequence != reported_backend_sequence)
				{
					const auto now = GetTickCount64();
					const auto age = backend.last_progress_tick != 0 &&
						now >= backend.last_progress_tick
						? std::chrono::milliseconds(now - backend.last_progress_tick)
						: std::chrono::milliseconds{};
					if (age >= std::chrono::seconds(5))
					{
						const auto confirmed = engine_backend_probe::get_backend_watchdog_status();
						if (confirmed.sequence == backend.sequence && confirmed.depth == backend.depth &&
							confirmed.entered_tick == backend.entered_tick &&
							confirmed.last_progress_tick == backend.last_progress_tick &&
							confirmed.phase == backend.phase)
						{
							reported_backend_sequence = backend.sequence;
							diagnostics::write_backend_stall_report(
								d3d11::get_graphics_status(), confirmed, age);
						}
					}
				}

				const auto trace_tick = GetTickCount64();
				if (debug_options::enabled(debug_options::probe::snapshots) &&
					!has_persisted_terminal_status &&
					trace_tick - last_live_trace_tick >= 2000)
				{
					last_live_trace_tick = trace_tick;
					bool terminal_before{};
					const auto terminal_identity_before =
						get_terminal_status_signature(terminal_before);
					// Persist vr_status on every watchdog checkpoint, including menu,
					// initialization, and non-terminal census states. This is deliberately
					// silent; the manual command remains the only periodic console printer.
					// It runs before the larger evidence checkpoint so a slow or blocked
					// artifact write cannot prevent the status file from advancing.
					const bool enabled = vr_enable != nullptr &&
						vr_enable->current.enabled;
					const auto status_snapshot_written =
						diagnostics::write_status_snapshot(enabled);

					const auto graphics = d3d11::get_graphics_status();
					const auto live_trace_written = graphics.generation != 0 &&
						diagnostics::write_live_trace_snapshot(graphics);
					bool terminal_artifacts_written{};
					if (!has_persisted_terminal_status && graphics.generation != 0)
					{
						terminal_artifacts_written =
							diagnostics::renderer_evidence::checkpoint();
					}
					bool terminal_after{};
					const auto terminal_identity_after =
						get_terminal_status_signature(terminal_after);
					// A safe-close message requires current terminal evidence and the
					// status snapshot from this exact stable checkpoint. Once proven, the
					// process-lifetime bundle is immutable. Stop periodic full-status and
					// live-trace serialization at that point: format_status includes the
					// multi-megabyte terminal GPU census, and copying it every two seconds
					// is not an eligible production hot path. Manual vr_status, crash, and
					// stall paths still persist fresh evidence on demand.
					checkpoint_terminal_status_snapshot(persisted_terminal_status,
						has_persisted_terminal_status, terminal_identity_before,
						terminal_before, terminal_identity_after, terminal_after,
						terminal_artifacts_written, live_trace_written,
						status_snapshot_written);
				}
				Sleep(250);
			}
		}

		void unsubscribe_graphics_events() noexcept
		{
			d3d11::listener_token tokens[5]{};
			{
				const std::lock_guard lock(listener_mutex);
				tokens[0] = std::exchange(device_created_token, 0);
				tokens[1] = std::exchange(device_destroying_token, 0);
				tokens[2] = std::exchange(present_pre_token, 0);
				tokens[3] = std::exchange(present_post_token, 0);
				tokens[4] = std::exchange(resize_before_token, 0);
			}

			for (const auto token : tokens)
			{
				d3d11::unsubscribe(token);
			}
		}

		void finalize_component_shutdown_if_ready() noexcept
		{
			if (!shutdown_started.load(std::memory_order_acquire) ||
				!runtime::get().shutdown_complete() ||
				callbacks_finalized.exchange(true, std::memory_order_acq_rel))
			{
				return;
			}
			alive.store(false, std::memory_order_release);
			unsubscribe_graphics_events();
		}

		void subscribe_graphics_events()
		{
			const std::lock_guard lock(listener_mutex);
			device_created_token = d3d11::subscribe_device_created(on_device_created);
			device_destroying_token = d3d11::subscribe_device_destroying(on_device_destroying);
			present_pre_token = d3d11::subscribe_present_pre(on_present_pre);
			present_post_token = d3d11::subscribe_present_post(on_present_post);
			resize_before_token = d3d11::subscribe_resize_before(on_resize_before);
		}

		void initialize_watchdog_status_dependencies()
		{
			// Run every watchdog/status getter once on the component loader thread
			// after runtime construction and callback subscription, but before the
			// watchdog exists. The initial file also records this configured baseline.
			(void)d3d11::get_graphics_status();
			(void)diagnostics::get_scene_hook_watchdog_status();
			(void)diagnostics::get_gpu_interop_watchdog_status();
			(void)engine_backend_probe::get_backend_watchdog_status();
			(void)engine_stereo_execution::get_status();
			const bool enabled = vr_enable != nullptr && vr_enable->current.enabled;
			// Warm mutexes/singletons without replacing an incident with the
			// pre-Present, disabled startup state (public reports #14/#44).
			(void)diagnostics::collect_status_text(enabled);
		}

		void configure_engine_probe()
		{
			const auto identity = target_identity::get();
			const auto executable = utils::hook_validation::validate_executable_target(
				reinterpret_cast<const void*>(0x14076D7B0));
			const auto bridge_status = engine_stereo_bridge::get_status();
			engine_stereo_probe::configure_target({
				identity.original_sha256,
				identity.loaded_sha256,
				identity.loaded_pe_timestamp,
				identity.loaded_image_size,
				static_cast<bool>(executable),
				bridge_status.render_hook_installed,
			});
			const auto requested = vr_engine_probe != nullptr
				? static_cast<engine_stereo_probe::mode>(vr_engine_probe->current.integer)
				: engine_stereo_probe::mode::off;
			const auto selected = requested <= engine_stereo_probe::mode::observe
				? requested : engine_stereo_probe::mode::off;
			engine_stereo_probe::set_mode(selected);
			engine_stereo_probe::set_trace_enabled(vr_engine_probe_trace != nullptr &&
				vr_engine_probe_trace->current.enabled);
			engine_backend_probe::set_device_generation(
				d3d11::get_device_snapshot().generation);
			engine_view_probe::set_enabled(engine_stereo_probe::is_active());
			engine_backend_probe::set_enabled(engine_stereo_probe::is_active());
			const bool target_matched =
				engine_stereo_probe::get_status().gate == engine_stereo_probe::target_gate::matched;
			engine_stereo_bridge::configure_target(target_matched);
			head_pose_bridge::configure_target(target_matched);
		}

		void print_status()
		{
			if (!is_alive())
			{
				return;
			}

			diagnostics::print_status(vr_enable && vr_enable->current.enabled);
		}

		void reset_engine_probe()
		{
			// Production evidence is deliberately one coherent process-lifetime
			// transaction. Individual module reset APIs remain available to isolated
			// tests, but cannot safely reset the renderer's immutable artifact set.
			console::error("[VR] vr_engineProbe_reset is disabled: complete VR evidence "
				"is a process-lifetime one-shot; restart MWR VR to sample again\n");
		}

		void dump_engine_probe()
		{
			std::array<engine_stereo_probe::trace_event, 32> events{};
			const auto count = engine_stereo_probe::read_recent_events(events.data(), events.size());
			console::info("[VR] engine probe trace events=%llu\n", static_cast<unsigned long long>(count));
			for (std::size_t index = 0; index < count; ++index)
			{
				const auto& event = events[index];
				console::info("[VR] trace seq=%llu phase=%s frame=%llu tid=%u depth=%u valid=%s hash=%llu\n",
					static_cast<unsigned long long>(event.sequence),
					engine_stereo_probe::to_string(event.phase),
					static_cast<unsigned long long>(event.renderer_frame_id), event.thread_id,
					event.recursion_depth, event.camera_valid ? "yes" : "no",
					static_cast<unsigned long long>(event.camera_hash));
			}
			const auto view_trace = engine_view_probe::format_recent(128);
			console::print_text(console::con_type_info, view_trace);
			const auto backend_trace = engine_backend_probe::format_recent(256);
			console::print_text(console::con_type_info, backend_trace);
		}


		void request_reinitialize()
		{
			if (!is_accepting_work())
			{
				return;
			}

			configure_engine_probe();
			const bool requested_enabled = vr_enable && vr_enable->current.enabled;
			const bool enabled = requested_enabled;

			engine_stereo_bridge::set_enabled(false);
			engine_stereo_bridge::invalidate_views();
			engine_stereo_owner_pass::request_temporal_history_reset();
			head_pose_bridge::set_enabled(false);
			head_pose_bridge::invalidate_pose();
			if (vr_world_scale != nullptr)
			{
				engine_stereo_bridge::set_world_scale(vr_world_scale->current.value);
				head_pose_bridge::set_world_scale(vr_world_scale->current.value);
			}
			if(vr_first_person_scale)
				first_person_size::requested.store(vr_first_person_scale->current.value,std::memory_order_relaxed);
			if(vr_hand_scale)
				first_person_size::hand_requested.store(vr_hand_scale->current.value,std::memory_order_relaxed);
			if (vr_render_scale)
				render_tuning::render_scale.store(vr_render_scale->current.value, std::memory_order_relaxed);
			if (vr_sharpening)
				render_tuning::sharpening.store(vr_sharpening->current.value, std::memory_order_relaxed);
			if (vr_hidden_area_mesh)
				render_tuning::hidden_area_mesh.store(vr_hidden_area_mesh->current.enabled, std::memory_order_relaxed);
			if (vr_tight_culling)
			{
				vr_tight_culling->current.enabled = false;
				vr_tight_culling->latched.enabled = false;
			}
			render_tuning::tight_culling.store(false, std::memory_order_relaxed);
			if (vr_alternate_eye)
				render_tuning::alternate_eye.store(vr_alternate_eye->current.enabled, std::memory_order_relaxed);
			if (vr_fsr)
				render_tuning::fsr.store(vr_fsr->current.enabled, std::memory_order_relaxed);
			if (vr_lod_scale)
				render_tuning::lod_scale.store(vr_lod_scale->current.value, std::memory_order_relaxed);
			if (vr_adaptive_lod)
				render_tuning::adaptive_lod.store(vr_adaptive_lod->current.enabled, std::memory_order_relaxed);
			engine_stereo_bridge::set_swap_eyes(vr_engine_swap_eyes != nullptr &&
				vr_engine_swap_eyes->current.enabled);

			auto& vr_runtime = runtime::get();
			vr_runtime.set_scene_mode(scene_mode::engine_stereo);
			vr_runtime.set_desired_enabled(enabled);
			vr_runtime.request_reinitialize();
			engine_stereo_bridge::invalidate_views();
			// H2's original scene call may continue for its desktop surface, but it is
			// never captured as a VR substitute when a native pair is unavailable.
			engine_stereo_bridge::set_enabled(enabled);
			const bool head_tracking_enabled = enabled && vr_head_tracking != nullptr &&
				vr_head_tracking->current.enabled;
			head_pose_bridge::set_enabled(head_tracking_enabled);
			if (head_tracking_enabled)
			{
				head_pose_bridge::request_recenter();
			}
			if (enabled)
			{
				const auto hooks_enabled = d3d11::enable_graphics_hooks();
				if (!hooks_enabled)
				{
					console::warn("[VR] graphics hooks are not active yet; waiting for a D3D11 device\n");
				}
			}
			console::info("[VR] reinitialize requested (desired=%s); pending until Present-pre\n",
				enabled ? "enabled" : "disabled");
		}

		void recenter_head_tracking()
		{
			if (!is_accepting_work()) return;
			engine_stereo_owner_pass::request_temporal_history_reset();
			head_pose_bridge::request_recenter();
			native_menu::recenter();
			console::info("[VR] head tracking recenter requested; the next valid runtime pose becomes neutral\n");
		}
	}

	class component final : public component_interface
	{
	public:
		void post_unpack() override
		{
			static auto hands=settings::control_hand.values;
			static auto holsters=settings::pistol_holster_side.values;
			auto* controls=dvars::register_enum(settings::control_hand.name,hands.data(),0,game::DVAR_FLAG_SAVED,"Control hand; requires restart");
			auto* holster=dvars::register_enum(settings::pistol_holster_side.name,holsters.data(),0,game::DVAR_FLAG_SAVED,"Default pistol holster side; requires restart");
			if(controls)controls->current.integer=controls->latched.integer=int(handedness::left_controls.load());
			if(holster)holster->current.integer=holster->latched.integer=int(handedness::left_holster.load());
			for (std::size_t i{}; i < debug_options::names.size(); ++i)
			{
				// Startup hooks use the launcher's frozen selection. Seed the native
				// saved value too: late registration/profile writes must not persist
				// the reset default over an enabled launcher selection.
				auto* setting=dvars::register_bool(debug_options::names[i], false,
					game::DVAR_FLAG_SAVED, "Optional VR diagnostic; requires game restart");
				const bool selected=debug_options::enabled(static_cast<debug_options::probe>(i));
				if(setting)setting->current.enabled=setting->latched.enabled=selected;
				if(selected)console::info("[VR debug] %s enabled at startup\n",debug_options::names[i]);
			}
			static auto pose_modes = settings::controller_pose_mode.values;
			dvars::register_enum(settings::controller_pose_mode.name, pose_modes.data(),
				settings::controller_pose_mode.default_index, game::DVAR_FLAG_SAVED,
				"Controller pose pipeline; standard or legacy rollback; requires game restart");
			static auto runtime_backends = settings::runtime_backend.values;
			dvars::register_enum(settings::runtime_backend.name, runtime_backends.data(),
				settings::runtime_backend.default_index, game::DVAR_FLAG_SAVED,
				"VR backend for game startup; select it before entering the game");
			static auto killfeed_styles = settings::killfeed_style.values;
			dvars::register_enum(settings::killfeed_style.name, killfeed_styles.data(),
				settings::killfeed_style.default_index, game::DVAR_FLAG_SAVED,
				"Local player hit and kill feedback audio style");
			vr_enable = dvars::register_bool("vr_enable", true, game::DVAR_FLAG_SAVED,
				"Enable VR rendering after vr_reinit");
			static const char* probe_modes[]{"off", "observe", nullptr};
			vr_engine_probe = dvars::register_enum("vr_engineProbe", probe_modes, 1, game::DVAR_FLAG_NONE,
				"CPU-only H2 view transaction observation mode");
			vr_engine_probe_trace = dvars::register_bool("vr_engineProbeTrace", false, game::DVAR_FLAG_NONE,
				"Capture fixed-size engine stereo probe trace events");
			vr_head_tracking = dvars::register_bool("vr_headTracking", true, game::DVAR_FLAG_SAVED,
				"Apply HMD rotation and room-scale translation to the final game camera; apply with vr_reinit");
			vr_world_scale = dvars::register_float("vr_worldScale", 39.3700787f,
				0.01f, 10000.0f, game::DVAR_FLAG_SAVED,
				"Game units per VR meter for head tracking and stereo; apply with vr_reinit");
			vr_first_person_scale=dvars::register_float(settings::first_person_scale.name,
				settings::first_person_scale.default_value,settings::first_person_scale.min,
				settings::first_person_scale.max,game::DVAR_FLAG_SAVED,"First-person geometry size; restart to apply");
			vr_hand_scale=dvars::register_float(settings::hand_scale.name,
				settings::hand_scale.default_value,settings::hand_scale.min,
				settings::hand_scale.max,game::DVAR_FLAG_SAVED,"First-person hands/arms size only (weapons stay 100%); restart to apply");
			vr_render_scale = dvars::register_float(settings::render_scale.name,
				settings::render_scale.default_value, settings::render_scale.min,
				settings::render_scale.max, game::DVAR_FLAG_SAVED,
				"VR render resolution scale multiplier (0.5 to 1.2); apply with vr_reinit or restart");
			vr_sharpening = dvars::register_float(settings::sharpening.name,
				settings::sharpening.default_value, settings::sharpening.min,
				settings::sharpening.max, game::DVAR_FLAG_SAVED,
				"FidelityFX CAS sharpening strength (0.0 to 1.0); applies immediately");
			vr_hidden_area_mesh = dvars::register_bool(settings::hidden_area_mesh.name,
				settings::hidden_area_mesh.default_value, game::DVAR_FLAG_SAVED,
				"Mask invisible peripheral OpenXR lens corners via depth pre-stamp; applies immediately");
			vr_tight_culling = dvars::register_bool("vr_tightCulling", false, game::DVAR_FLAG_SAVED,
				"Disabled: full conservative stereo culling union prevents edge geometry pop-in");
			vr_fix_umbra_culling = dvars::register_bool("vr_disableUmbra", false, game::DVAR_FLAG_SAVED,
				"Disable single-eye Umbra occlusion culling in VR (off by default to preserve CPU performance)");
			vr_alternate_eye = dvars::register_bool(settings::alternate_eye.name,
				settings::alternate_eye.default_value, game::DVAR_FLAG_SAVED,
				"Alternate Eye Rendering (AER, OpenXR only): render 1 eye per frame to reduce CPU/GPU load (90/120 Hz recommended; overrides vr_halfRate)");
			vr_fsr = dvars::register_bool(settings::fsr.name,
				settings::fsr.default_value, game::DVAR_FLAG_SAVED,
				"AMD FidelityFX FSR 1.0 (EASU + RCAS) spatial upscaling when render scale < 100%; applies immediately");
			vr_lod_scale = dvars::register_float("vr_lodScale", 1.0f, 1.0f, 3.0f, game::DVAR_FLAG_SAVED,
				"VR rigid/world LOD multiplier (1.0=native, 1.5=balanced, 2.0=CPU perf, 2.5=ultra-CPU); applies immediately");
			vr_lod_bias = dvars::register_float("vr_lodBias", -250.0f, -1000.0f, 0.0f, game::DVAR_FLAG_SAVED,
				"LOD distance bias in VR (more negative = higher detail further away, 0 = vanilla)");
			vr_adaptive_lod = dvars::register_bool("vr_adaptiveLod", false, game::DVAR_FLAG_SAVED,
				"Automatically raise distant rigid LOD when CPU frame time exceeds budget; applies immediately");
			vr_engine_swap_eyes = dvars::register_bool("vr_engineSwapEyes", false, game::DVAR_FLAG_SAVED,
				"Swap the engine stereo left and right eye assignment; apply with vr_reinit");
			vr_desktop_fov = dvars::register_float("vr_desktopFov", desktop_mirror::default_horizontal_fov,
				30.0f, 120.0f, game::DVAR_FLAG_SAVED,
				"Desktop horizontal FOV in degrees; limited to the right-eye image, applies immediately");
			static const char* desktop_aspect_modes[]{"16:9", "window", "4:3", nullptr};
			dvars::register_enum("vr_desktopAspect", desktop_aspect_modes, 0, game::DVAR_FLAG_SAVED,
				"Desktop mirror aspect ratio for OBS/capture: 16:9 (default), window, or 4:3");

			callbacks_finalized.store(false, std::memory_order_release);
			shutdown_started.store(false, std::memory_order_release);
			accepting_work.store(true, std::memory_order_release);
			alive.store(true, std::memory_order_release);
			enable_vr_scheduler_precision();
			// runtime::get() owns a function-local singleton whose constructor may
			// select the runtime backend. Its first use must remain on this expected
			// main/loader thread, never the watchdog or a Present callback.
			(void)runtime::get();
			configure_engine_probe();
			subscribe_graphics_events();
			initialize_watchdog_status_dependencies();

			scheduler::loop(on_renderer_frame, scheduler::pipeline::renderer);
			scheduler::loop(monitor_present_progress, scheduler::pipeline::async, 250ms);
			command::add("vr_status", print_status);
			diagnostics::support::start([]{return vr_enable&&vr_enable->current.enabled;});
			command::add("vr_diagnose", diagnostics::support::request);
			command::add("vr_reinit", request_reinitialize);
			command::add("vr_recenter", recenter_head_tracking);
			command::add("vr_engineProbe_reset", reset_engine_probe);
			command::add("vr_engineProbe_dump", dump_engine_probe);
			// Apply the saved VR configuration once the game main loop is alive. A
			// first-time h2v install defaults to enabled strict native stereo/head
			// tracking; users who save vr_enable=0 retain an automatic non-VR startup.
			scheduler::once(request_reinitialize, scheduler::pipeline::main);

			// MWR port test aid: headless runs (mock runtime) refresh the status
			// report periodically instead of requiring the in-game console.
			if (GetEnvironmentVariableA("OVERLORD_MWR_STATUS_INTERVAL", nullptr, 0) != 0)
			{
				scheduler::loop([]
				{
					(void)diagnostics::write_status_snapshot(vr_enable && vr_enable->current.enabled);
				}, scheduler::pipeline::async, 10s);
			}
			// MWR port dev aid (opt-in via OVERLORD_MWR_CMD_FILE to avoid main-thread disk I/O).
			if (GetEnvironmentVariableA("OVERLORD_MWR_CMD_FILE", nullptr, 0) != 0)
			{
				scheduler::loop([]
				{
					std::ifstream file("overlord_cmd.txt");
					if (!file) return;
					const std::string commands{std::istreambuf_iterator<char>(file), {}};
					file.close();
					std::remove("overlord_cmd.txt");
					if (!commands.empty()) command::execute(commands, false);
				}, scheduler::pipeline::main, 1s);
			}
			// MWR: native walk/sprint view bob moves the stereo camera. vr_cameraBob=0
			// (default) holds the bob amplitudes and cycle speeds at zero; 1 restores them.
			camera_bob = dvars::register_bool(settings::camera_bob, false, game::DVAR_FLAG_SAVED,
				"Native walk/sprint camera bob in VR");
			scheduler::loop([]
			{
				if (!vr_enable || !vr_enable->current.enabled) return;
				const bool keep = camera_bob && camera_bob->current.enabled;
				static constexpr const char* bob_names[]{"bg_viewBobMax", "bg_viewBobAmplitudeBase",
					"bg_viewBobAmplitudeRoll", "player_sprintCameraBob", "player_walkCameraBob"};
				static std::array<game::dvar_t*, 5> bob_dvars{};
				for (std::size_t i = 0; i < bob_dvars.size(); ++i)
				{
					if (!bob_dvars[i]) bob_dvars[i] = game::Dvar_FindVar(bob_names[i]);
					if (auto* dvar = bob_dvars[i]; dvar && dvar->type == game::dvar_type::value)
					{
						const float wanted = keep ? dvar->reset.value : 0.f;
						if (dvar->current.value != wanted) dvar->current.value = dvar->latched.value = wanted;
					}
				}
			}, scheduler::pipeline::main, 1s);
			// MWR: native depth of field (ADS focus blur, scripted DOF) blurs the whole
			// stereo image in VR. Keep it off while VR runs.
			scheduler::loop([]
			{
				if (!vr_enable || !vr_enable->current.enabled) return;
				static constexpr const char* dof_names[]{"r_dof_enable", "r_dof_physical_enable"};
				static std::array<game::dvar_t*, 2> dof_dvars{};
				for (std::size_t i = 0; i < dof_dvars.size(); ++i)
				{
					if (!dof_dvars[i]) dof_dvars[i] = game::Dvar_FindVar(dof_names[i]);
					if (const auto* dvar = dof_dvars[i]; dvar && dvar->current.enabled)
						command::execute(std::string(dof_names[i]) + " 0", true);
				}
			}, scheduler::pipeline::main, 1s);
			// MWR: keep r_tessellation/r_subdiv disabled (matches Overlord / prevents
			// ground disappearance). Only disable Umbra 3 occlusion culling when
			// vr_disableUmbra is explicitly enabled so CPU occlusion stays active by default.
			scheduler::loop([]
			{
				if (!vr_enable || !vr_enable->current.enabled) return;

				const bool disable_umbra = vr_fix_umbra_culling && vr_fix_umbra_culling->current.enabled;
				static bool logged = false;
				std::string dvar_report;
				const bool want_log = !logged;

				static constexpr const char* cull_names[]{"r_umbra", "r_umbraExclusive", "r_useUmbra", "r_tessellation", "r_subdiv", "r_dof_enable", "r_dof_physical_enable"};
				static std::array<game::dvar_t*, 7> cull_dvars{};
				for (std::size_t i = 0; i < cull_dvars.size(); ++i)
				{
					const auto* name = cull_names[i];
					const bool is_umbra = i < 3;
					if (!cull_dvars[i]) cull_dvars[i] = game::Dvar_FindVar(name);
					auto* dvar = cull_dvars[i];
					if (!dvar)
					{
						if (want_log) dvar_report += std::string(name) + "=missing\n";
						continue;
					}
					const bool is_int_or_enum = (dvar->type == game::dvar_type::integer ||
						dvar->type == game::dvar_type::enumeration);
					const int before = is_int_or_enum ? dvar->current.integer : (dvar->current.enabled ? 1 : 0);
					if (!is_umbra || disable_umbra)
					{
						if (dvar->type == game::dvar_type::boolean && dvar->current.enabled)
						{
							dvar->current.enabled = false;
							dvar->latched.enabled = false;
						}
						else if (is_int_or_enum && dvar->current.integer != 0)
						{
							dvar->current.integer = 0;
							dvar->latched.integer = 0;
						}
					}
					if (want_log)
					{
						char line[128]{};
						const int after = is_int_or_enum ? dvar->current.integer : (dvar->current.enabled ? 1 : 0);
						std::snprintf(line, sizeof(line), "%s type=%d before=%d after=%d\n",
							name, static_cast<int>(dvar->type), before, after);
						dvar_report += line;
					}
				}

				struct portal_target { const char* name; float value; };
				constexpr portal_target portals[]{
					{"r_portalMinClipArea", 0.0f},
					{"r_portalBevels", 1.0f},
				};
				static std::array<game::dvar_t*, 2> portal_dvars{};
				for (std::size_t i = 0; i < 2; ++i)
				{
					const auto& pt = portals[i];
					if (!portal_dvars[i]) portal_dvars[i] = game::Dvar_FindVar(pt.name);
					auto* dvar = portal_dvars[i];
					if (!dvar)
					{
						if (want_log) dvar_report += std::string(pt.name) + "=missing\n";
						continue;
					}
					const float before = dvar->current.value;
					if (dvar->type == game::dvar_type::value)
					{
						const float clamped = std::clamp(pt.value, dvar->domain.value.min, dvar->domain.value.max);
						if (std::abs(dvar->current.value - clamped) > 0.0001f)
						{
							dvar->current.value = clamped;
							dvar->latched.value = clamped;
						}
					}
					if (want_log)
					{
						char line[128]{};
						std::snprintf(line, sizeof(line), "%s type=%d before=%.4f after=%.4f (range %.4f..%.4f)\n",
							pt.name, static_cast<int>(dvar->type), before, dvar->current.value,
							dvar->domain.value.min, dvar->domain.value.max);
						dvar_report += line;
					}
				}

				if (!logged)
				{
					const auto cu = engine_stereo_renderer::get_culling_union_status();
					if (cu.applications > 0)
					{
						FILE* f = nullptr;
						fopen_s(&f, "overlord_culling.log", "w");
						if (f)
						{
							std::fprintf(f, "[%llu] MWR culling snapshot\n",
								static_cast<unsigned long long>(GetTickCount64()));
							std::fprintf(f, "culling_union: attempts=%llu applications=%llu failures=%llu\n",
								static_cast<unsigned long long>(cu.attempts),
								static_cast<unsigned long long>(cu.applications),
								static_cast<unsigned long long>(cu.failures));
							std::fprintf(f, "tan: L=%.4f R=%.4f D=%.4f U=%.4f near=%.4f horiz_exp=%.4f\n",
								cu.tan_left, cu.tan_right, cu.tan_down, cu.tan_up,
								cu.near_distance_units, cu.horizontal_origin_expansion);
							std::fprintf(f, "fx_culling: attempts=%llu applications=%llu failures=%llu\n",
								static_cast<unsigned long long>(cu.fx_attempts),
								static_cast<unsigned long long>(cu.fx_applications),
								static_cast<unsigned long long>(cu.fx_failures));
							const auto ts = engine_stereo_tessellation::get_status();
							std::fprintf(f, "tessellation: hooks=%d prepared=%llu applied=%llu rejected=%llu\n",
								ts.hooks ? 1 : 0,
								static_cast<unsigned long long>(ts.prepared),
								static_cast<unsigned long long>(ts.applied),
								static_cast<unsigned long long>(ts.rejected));
							std::fprintf(f, "%s", dvar_report.c_str());
							std::fclose(f);
						}
						logged = true;
					}
				}
			}, scheduler::pipeline::main, 1s);
			if (char autoexec[256]{}; GetEnvironmentVariableA("OVERLORD_MWR_AUTOEXEC", autoexec, sizeof(autoexec)) != 0)
			{
				const std::string commands{autoexec};
				scheduler::on_game_initialized([commands]
				{
					command::execute(commands, false);
				}, scheduler::pipeline::main, 3s);
			}

			stall_watchdog_stop.store(false, std::memory_order_release);
			stall_watchdog = std::thread(monitor_scene_hook_stall);
		}

		void pre_destroy() override
		{
			diagnostics::support::stop();
			accepting_work.store(false, std::memory_order_release);
			shutdown_started.store(true, std::memory_order_release);
			stall_watchdog_stop.store(true, std::memory_order_release);
			if (stall_watchdog.joinable()) stall_watchdog.join();
			engine_stereo_bridge::set_enabled(false);
			engine_stereo_bridge::invalidate_views();
			head_pose_bridge::set_enabled(false);
			head_pose_bridge::invalidate_pose();
			engine_stereo_probe::stop();
			engine_view_probe::set_enabled(false);
			engine_backend_probe::set_enabled(false);
			d3d11::detail::set_vr_present_paced(false);
			engine_stereo_output_merger::set_post_clear_depth_hook(nullptr);
			hidden_area_mask::invalidate_device();
			runtime::get().shutdown();
			disable_vr_scheduler_precision();
			finalize_component_shutdown_if_ready();
		}
	};
}

REGISTER_COMPONENT(vr::component)
