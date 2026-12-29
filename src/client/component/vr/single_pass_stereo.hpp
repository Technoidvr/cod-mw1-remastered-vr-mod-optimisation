#pragma once

#include "component/d3d11.hpp"
#include "dxbc_stereo_patcher.hpp"
#include "engine_stereo_view.hpp"
#include "component/command.hpp"
#include "component/console.hpp"
#include "game/dvars.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <windows.h>

namespace vr::single_pass_stereo
{
	struct mat4
	{
		std::array<float, 16> m{}; // row-major, row-vector convention: v' = v * m
	};

	[[nodiscard]] inline mat4 multiply(const mat4& a, const mat4& b) noexcept
	{
		mat4 r{};
		for (int i = 0; i < 4; ++i)
		{
			for (int j = 0; j < 4; ++j)
			{
				float s = 0.0f;
				for (int k = 0; k < 4; ++k)
					s += a.m[static_cast<std::size_t>(i * 4 + k)] * b.m[static_cast<std::size_t>(k * 4 + j)];
				r.m[static_cast<std::size_t>(i * 4 + j)] = s;
			}
		}
		return r;
	}

	[[nodiscard]] inline mat4 transpose(const mat4& a) noexcept
	{
		mat4 r{};
		for (int i = 0; i < 4; ++i)
			for (int j = 0; j < 4; ++j)
				r.m[static_cast<std::size_t>(i * 4 + j)] = a.m[static_cast<std::size_t>(j * 4 + i)];
		return r;
	}

	[[nodiscard]] inline bool invert(const mat4& src, mat4& out) noexcept
	{
		// Gauss-Jordan 4x4 inversion with partial pivoting.
		double a[4][8]{};
		for (int r = 0; r < 4; ++r)
		{
			for (int c = 0; c < 4; ++c)
				a[r][c] = static_cast<double>(src.m[static_cast<std::size_t>(r * 4 + c)]);
			a[r][4 + r] = 1.0;
		}
		for (int col = 0; col < 4; ++col)
		{
			int pivot = col;
			double best = std::abs(a[col][col]);
			for (int r = col + 1; r < 4; ++r)
			{
				const double v = std::abs(a[r][col]);
				if (v > best) { best = v; pivot = r; }
			}
			if (best < 1e-12 || !std::isfinite(best)) return false;
			if (pivot != col)
				for (int c = 0; c < 8; ++c)
					std::swap(a[col][c], a[pivot][c]);
			const double div = a[col][col];
			for (int c = 0; c < 8; ++c) a[col][c] /= div;
			for (int r = 0; r < 4; ++r)
			{
				if (r == col) continue;
				const double factor = a[r][col];
				for (int c = 0; c < 8; ++c) a[r][c] -= factor * a[col][c];
			}
		}
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c)
				out.m[static_cast<std::size_t>(r * 4 + c)] = static_cast<float>(a[r][4 + c]);
		return true;
	}

	struct stereo_cb_data
	{
		std::array<float, 16> clip0_to_clip1_t{}; // transposed for dp4 row-vector multiply
		std::uint32_t enable_flag{1u};
		std::uint32_t pad[3]{};
	};
	static_assert(sizeof(stereo_cb_data) == 80u);

	struct mirror_entry
	{
		Microsoft::WRL::ComPtr<ID3D11Texture2D> native_tex;
		Microsoft::WRL::ComPtr<ID3D11Texture2D> array_tex;
		std::unordered_map<std::uint32_t, Microsoft::WRL::ComPtr<ID3D11RenderTargetView>> rtvs;
		std::unordered_map<std::uint32_t, Microsoft::WRL::ComPtr<ID3D11DepthStencilView>> dsvs;
		bool is_depth{};
		bool touched_this_frame{};
		bool dirty_eye0{};
		bool copied_eye1{};
	};

	struct pass_mirrors
	{
		std::array<mirror_entry*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvs{};
		UINT rtv_count{};
		mirror_entry* dsv{};
	};

	struct state_t
	{
		game::dvar_t* enabled_dvar{};
		bool initialized{};
		bool caps_checked{};
		bool caps_supported{};
		std::uint64_t device_generation{};
		Microsoft::WRL::ComPtr<ID3D11Device> device;
		ID3D11DeviceContext* context{};
		Microsoft::WRL::ComPtr<ID3D11Buffer> stereo_cb;

		// Per-frame state (owned by backend render thread only).
		bool pair_active{};
		std::uint32_t active_eye{0xFFFFFFFFu};
		std::uint32_t last_scene_width{};
		std::uint32_t last_scene_height{};
		std::uint32_t scene_width{};
		std::uint32_t scene_height{};
		stereo_cb_data cb_data{};
		bool in_mirrored_pass{};
		ID3D11RenderTargetView* primary_scene_rtv{};
		bool primary_scene_phase_done{};
		bool eye1_primary_phase_done{};
		std::array<mirror_entry*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> active_rtv_mirrors{};
		std::uint32_t active_rtv_count{};
		mirror_entry* active_dsv_mirror{};

		// Caches
		std::mutex mutex;
		std::unordered_map<ID3D11VertexShader*, Microsoft::WRL::ComPtr<ID3D11VertexShader>> vs_cache;
		std::unordered_set<ID3D11VertexShader*> vs_rejected;
		std::unordered_map<ID3D11Texture2D*, mirror_entry> tex_mirrors;
		std::unordered_map<ID3D11Texture2D*, ID3D11Texture2D*> array_tex_to_native;
		std::unordered_set<ID3D11RenderTargetView*> mirrored_rtv_set;
		std::unordered_set<ID3D11DepthStencilView*> mirrored_dsv_set;
		std::unordered_map<ID3D11RenderTargetView*, ID3D11RenderTargetView*> rtv_to_mirror;
		std::unordered_map<ID3D11DepthStencilView*, ID3D11DepthStencilView*> dsv_to_mirror;
		std::unordered_set<ID3D11RenderTargetView*> raw_rtvs_mirrored;
		std::unordered_set<ID3D11DepthStencilView*> raw_dsvs_mirrored;
		std::unordered_map<std::uint64_t, pass_mirrors> stereo_passes_done;

		// Telemetry
		std::atomic_uint64_t total_pairs_seen{};
		std::atomic_uint64_t pairs_run{};
		std::atomic_uint64_t om_calls{};
		std::atomic_uint64_t om_matched{};
		std::atomic_uint64_t vs_patched{};
		std::atomic_uint64_t vs_failed{};
		std::atomic_uint64_t draws_instanced{};
		std::atomic_uint64_t draws_skipped_eye1{};
		std::atomic_uint64_t draws_fallback{};
		std::atomic_uint64_t copies_eye0{};
		std::atomic_uint64_t copies_eye1{};
		std::atomic<const char*> last_reject{"none"};
		std::atomic<const char*> last_om_reject{"none"};
		bool log_opened{};
		std::uint64_t last_log_tick{};
		std::uint64_t prev_total_pairs{};
		std::uint64_t prev_instanced{};
		std::uint64_t prev_skipped{};
		std::uint64_t prev_fallback{};
		struct pass_diag_entry
		{
			UINT rtv_count{};
			UINT rtv0_fmt{};
			UINT dsv_fmt{};
			std::uintptr_t rtv0_ptr{};
			std::uintptr_t dsv_ptr{};
		};
		std::array<pass_diag_entry, 16> pass_diag{};
		std::uint32_t pass_diag_count{};
		bool pass_table_dumped{};
	};

	inline state_t& state() noexcept
	{
		static state_t s{};
		return s;
	}

	inline void register_controls() noexcept
	{
		auto& s = state();
		if (s.initialized) return;
		s.initialized = true;
		s.enabled_dvar = dvars::register_bool("vr_singlePass", true, game::DVAR_FLAG_SAVED,
			"Enable experimental D3D11 Instanced Single-Pass Stereo for G-buffer/depth passes");
		command::add("vr_singlePass_status", []
		{
			const auto& st = state();
			console::info("[VR SinglePass] enabled=%d caps=%d pairs=%llu vs_ok=%llu vs_fail=%llu "
				"instanced=%llu skipped_e1=%llu fallback=%llu copies=(%llu,%llu) last_reject=%s\n",
				(st.enabled_dvar && st.enabled_dvar->current.enabled) ? 1 : 0,
				st.caps_supported ? 1 : 0,
				static_cast<unsigned long long>(st.pairs_run.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(st.vs_patched.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(st.vs_failed.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(st.draws_instanced.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(st.draws_skipped_eye1.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(st.draws_fallback.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(st.copies_eye0.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(st.copies_eye1.load(std::memory_order_relaxed)),
				st.last_reject.load(std::memory_order_relaxed));
		});
	}

	[[nodiscard]] inline bool is_enabled() noexcept
	{
		const auto& s = state();
		return s.initialized && s.enabled_dvar && s.enabled_dvar->current.enabled;
	}

	inline void reset_caches() noexcept
	{
		auto& s = state();
		std::lock_guard lock(s.mutex);
		s.vs_cache.clear();
		s.vs_rejected.clear();
		s.tex_mirrors.clear();
		s.array_tex_to_native.clear();
		s.mirrored_rtv_set.clear();
		s.mirrored_dsv_set.clear();
		s.rtv_to_mirror.clear();
		s.dsv_to_mirror.clear();
		s.raw_rtvs_mirrored.clear();
		s.raw_dsvs_mirrored.clear();
		s.stereo_passes_done.clear();
		s.stereo_cb.Reset();
		s.caps_checked = false;
		s.caps_supported = false;
		s.active_rtv_mirrors = {};
		s.active_rtv_count = 0;
		s.active_dsv_mirror = nullptr;
		s.device.Reset();
		s.in_mirrored_pass = false;
	}

	inline void ensure_device_ready(ID3D11DeviceContext* const context, const std::uint64_t generation) noexcept
	{
		auto& s = state();
		if (s.device_generation != generation || s.context != context)
		{
			reset_caches();
			s.device_generation = generation;
			s.context = context;
			if (context)
				context->GetDevice(&s.device);
		}
		if (!s.caps_checked && s.device)
		{
			s.caps_checked = true;
			D3D11_FEATURE_DATA_D3D11_OPTIONS3 opts3{};
			if (SUCCEEDED(s.device->CheckFeatureSupport(
				D3D11_FEATURE_D3D11_OPTIONS3, &opts3, sizeof(opts3))))
			{
				s.caps_supported = opts3.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer != FALSE;
			}
			else
			{
				s.caps_supported = false;
			}
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = sizeof(stereo_cb_data);
			desc.Usage = D3D11_USAGE_DYNAMIC;
			desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			(void)s.device->CreateBuffer(&desc, nullptr, &s.stereo_cb);
			console::info("[VR SinglePass] hardware VPAndRTArrayIndexFromAnyShaderFeedingRasterizer=%d cb=%d\n",
				s.caps_supported ? 1 : 0, s.stereo_cb ? 1 : 0);
		}
	}

	[[nodiscard]] inline bool compute_clip_reprojection(
		const std::uint8_t* const primary_record,
		const std::uint8_t* const secondary_record,
		stereo_cb_data& out) noexcept
	{
		if (!primary_record || !secondary_record) return false;
		constexpr std::size_t vp_off = engine_stereo_view::h2_current_view_projection_offset;
		constexpr std::size_t orig_off = engine_stereo_view::h2_view_origin_offset;

		mat4 vp0{};
		mat4 vp1{};
		std::array<float, 3> o0{};
		std::array<float, 3> o1{};
		std::memcpy(vp0.m.data(), primary_record + vp_off, sizeof(vp0.m));
		std::memcpy(vp1.m.data(), secondary_record + vp_off, sizeof(vp1.m));
		std::memcpy(o0.data(), primary_record + orig_off, sizeof(o0));
		std::memcpy(o1.data(), secondary_record + orig_off, sizeof(o1));

		mat4 inv_vp0{};
		if (!invert(vp0, inv_vp0)) return false;

		mat4 t_shift{};
		t_shift.m[0] = 1.0f;
		t_shift.m[5] = 1.0f;
		t_shift.m[10] = 1.0f;
		t_shift.m[15] = 1.0f;
		t_shift.m[12] = o0[0] - o1[0];
		t_shift.m[13] = o0[1] - o1[1];
		t_shift.m[14] = o0[2] - o1[2];

		const mat4 clip0_to_clip1 = multiply(multiply(inv_vp0, t_shift), vp1);
		out.clip0_to_clip1_t = transpose(clip0_to_clip1).m;
		out.enable_flag = 1u;
		out.pad[0] = out.pad[1] = out.pad[2] = 0u;
		for (const float v : out.clip0_to_clip1_t)
			if (!std::isfinite(v)) return false;
		return true;
	}

	inline void note_scene_size(const std::uint32_t width, const std::uint32_t height) noexcept
	{
		if (width == 0u || height == 0u) return;
		auto& s = state();
		if (s.last_scene_width != width || s.last_scene_height != height)
		{
			s.last_scene_width = width;
			s.last_scene_height = height;
			s.tex_mirrors.clear();
		s.array_tex_to_native.clear();
			s.mirrored_rtv_set.clear();
			s.mirrored_dsv_set.clear();
			s.rtv_to_mirror.clear();
			s.dsv_to_mirror.clear();
		}
	}

	inline void begin_pair(
		ID3D11DeviceContext* const context,
		const std::uint64_t device_generation,
		const std::uint8_t* const primary_record,
		const std::uint8_t* const secondary_record,
		const std::uint32_t scene_width_arg,
		const std::uint32_t scene_height_arg) noexcept
	{
		auto& s = state();
		s.pair_active = false;
		s.active_eye = 0xFFFFFFFFu;
		s.in_mirrored_pass = false;
		s.primary_scene_rtv = nullptr;
		s.primary_scene_phase_done = false;
		s.eye1_primary_phase_done = false;
		s.active_rtv_count = 0;
		s.active_dsv_mirror = nullptr;
		const std::uint32_t scene_width = scene_width_arg ? scene_width_arg : s.last_scene_width;
		const std::uint32_t scene_height = scene_height_arg ? scene_height_arg : s.last_scene_height;
		s.total_pairs_seen.fetch_add(1, std::memory_order_relaxed);
		if (!is_enabled() || !context || scene_width == 0u || scene_height == 0u) return;
		ensure_device_ready(context, device_generation);
		if (!s.caps_supported || !s.stereo_cb) return;
		if (!compute_clip_reprojection(primary_record, secondary_record, s.cb_data)) return;

		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(context->Map(s.stereo_cb.Get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)))
			return;
		std::memcpy(mapped.pData, &s.cb_data, sizeof(s.cb_data));
		context->Unmap(s.stereo_cb.Get(), 0u);

		s.scene_width = scene_width;
		s.scene_height = scene_height;
		s.raw_rtvs_mirrored.clear();
		s.raw_dsvs_mirrored.clear();
		s.stereo_passes_done.clear();
		for (auto& [_, entry] : s.tex_mirrors)
		{
			entry.touched_this_frame = false;
			entry.dirty_eye0 = false;
			entry.copied_eye1 = false;
		}
		s.pair_active = true;
		s.pairs_run.fetch_add(1, std::memory_order_relaxed);
	}

	inline void flush_active_mirrors(ID3D11DeviceContext* const context, const std::uint32_t eye) noexcept
	{
		auto& s = state();
		if (!s.in_mirrored_pass || !context || eye > 1u) return;
		auto copy_one = [&](mirror_entry* const e) noexcept
		{
			if (!e || !e->native_tex || !e->array_tex || !e->touched_this_frame) return;
			if (eye == 0u)
			{
				if (!e->dirty_eye0) return;
				context->CopySubresourceRegion(
					e->native_tex.Get(), 0u, 0u, 0u, 0u,
					e->array_tex.Get(), 0u, nullptr);
				e->dirty_eye0 = false;
				s.copies_eye0.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			if (e->copied_eye1) return;
			context->CopySubresourceRegion(
				e->native_tex.Get(), 0u, 0u, 0u, 0u,
				e->array_tex.Get(), 1u, nullptr);
			e->copied_eye1 = true;
			s.copies_eye1.fetch_add(1, std::memory_order_relaxed);
		};
		for (std::uint32_t i = 0; i < s.active_rtv_count; ++i)
			copy_one(s.active_rtv_mirrors[i]);
		copy_one(s.active_dsv_mirror);
		s.in_mirrored_pass = false;
		s.active_rtv_count = 0;
		s.active_dsv_mirror = nullptr;
	}

	inline void begin_eye(const std::uint32_t eye_index) noexcept
	{
		auto& s = state();
		if (!s.pair_active) return;
		s.active_eye = eye_index;
		s.in_mirrored_pass = false;
		s.active_rtv_count = 0;
		s.active_dsv_mirror = nullptr;
	}

	inline void end_eye(ID3D11DeviceContext* const context, const std::uint32_t eye_index) noexcept
	{
		auto& s = state();
		if (!s.pair_active) return;
		flush_active_mirrors(context, eye_index);
		s.active_eye = 0xFFFFFFFFu;
	}

	inline void maybe_write_periodic_log() noexcept
	{
		auto& s = state();
		if (!s.caps_checked) return;
		const std::uint64_t now = GetTickCount64();
		if (s.log_opened && now - s.last_log_tick < 2000ull) return;
		const std::uint64_t dt_ms = s.log_opened ? (now - s.last_log_tick) : 0ull;
		const std::uint64_t tot_pairs = s.total_pairs_seen.load(std::memory_order_relaxed);
		const std::uint64_t inst = s.draws_instanced.load(std::memory_order_relaxed);
		const std::uint64_t skip = s.draws_skipped_eye1.load(std::memory_order_relaxed);
		const std::uint64_t fall = s.draws_fallback.load(std::memory_order_relaxed);
		const std::uint64_t d_pairs = tot_pairs - s.prev_total_pairs;
		const std::uint64_t d_inst = inst - s.prev_instanced;
		const std::uint64_t d_skip = skip - s.prev_skipped;
		const std::uint64_t d_fall = fall - s.prev_fallback;
		const double est_fps = (dt_ms > 0ull) ? (static_cast<double>(d_pairs) * 1000.0 / static_cast<double>(dt_ms)) : 0.0;
		const double cov = (d_inst + d_fall > 0ull)
			? (100.0 * static_cast<double>(d_inst) / static_cast<double>(d_inst + d_fall))
			: 0.0;
		FILE* f = nullptr;
		if (fopen_s(&f, "overlord_singlepass.log", s.log_opened ? "a" : "w") == 0 && f)
		{
			std::fprintf(f,
				"[%llu] enabled=%d caps=%d fps=%.1f pairs=%llu (+%llu) om=%llu/%llu(%s) inst=%llu (+%llu) "
				"skip_e1=%llu (+%llu) fall=%llu (+%llu) cov=%.1f%% vs_ok=%llu vs_fail=%llu "
				"copies=(%llu,%llu) last_reject=%s\n",
				static_cast<unsigned long long>(now),
				is_enabled() ? 1 : 0,
				s.caps_supported ? 1 : 0,
				est_fps,
				static_cast<unsigned long long>(tot_pairs),
				static_cast<unsigned long long>(d_pairs),
				static_cast<unsigned long long>(s.om_matched.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(s.om_calls.load(std::memory_order_relaxed)),
				s.last_om_reject.load(std::memory_order_relaxed),
				static_cast<unsigned long long>(inst),
				static_cast<unsigned long long>(d_inst),
				static_cast<unsigned long long>(skip),
				static_cast<unsigned long long>(d_skip),
				static_cast<unsigned long long>(fall),
				static_cast<unsigned long long>(d_fall),
				cov,
				static_cast<unsigned long long>(s.vs_patched.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(s.vs_failed.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(s.copies_eye0.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(s.copies_eye1.load(std::memory_order_relaxed)),
				s.last_reject.load(std::memory_order_relaxed));
			if (!s.pass_table_dumped && s.pass_diag_count > 0u)
			{
				s.pass_table_dumped = true;
				for (std::uint32_t i = 0; i < s.pass_diag_count; ++i)
				{
					const auto& e = s.pass_diag[i];
					std::fprintf(f, "  [pass %u] rtv_count=%u rtv0_fmt=%u dsv_fmt=%u rtv0=%p dsv=%p\n",
						i, e.rtv_count, e.rtv0_fmt, e.dsv_fmt,
						reinterpret_cast<void*>(e.rtv0_ptr), reinterpret_cast<void*>(e.dsv_ptr));
				}
			}
			std::fclose(f);
		}
		s.log_opened = true;
		s.last_log_tick = now;
		s.prev_total_pairs = tot_pairs;
		s.prev_instanced = inst;
		s.prev_skipped = skip;
		s.prev_fallback = fall;
	}

	inline void end_pair() noexcept
	{
		auto& s = state();
		maybe_write_periodic_log();
		s.pair_active = false;
		s.active_eye = 0xFFFFFFFFu;
		s.in_mirrored_pass = false;
		s.primary_scene_rtv = nullptr;
		s.primary_scene_phase_done = false;
		s.eye1_primary_phase_done = false;
		s.active_rtv_count = 0;
		s.active_dsv_mirror = nullptr;
	}

	[[nodiscard]] inline std::uint64_t hash_pass_targets(
		const UINT rtv_count,
		ID3D11RenderTargetView* const* const rtvs,
		ID3D11DepthStencilView* const dsv) noexcept
	{
		std::uint64_t h = 14695981039346656037ull;
		auto mix = [&](const std::uint64_t v) noexcept
		{
			h ^= v;
			h *= 1099511628211ull;
		};
		mix(rtv_count);
		for (UINT i = 0; i < rtv_count; ++i)
			mix(reinterpret_cast<std::uintptr_t>(rtvs[i]));
		mix(reinterpret_cast<std::uintptr_t>(dsv));
		return h;
	}

	[[nodiscard]] inline mirror_entry* get_or_create_mirror(ID3D11Texture2D* const tex, const bool is_depth) noexcept
	{
		auto& s = state();
		if (!tex || !s.device) return nullptr;
		if (const auto it = s.tex_mirrors.find(tex); it != s.tex_mirrors.end())
			return &it->second;

		D3D11_TEXTURE2D_DESC desc{};
		tex->GetDesc(&desc);
		if (desc.Width != s.scene_width || desc.Height != s.scene_height)
		{
			s.last_om_reject.store("size_mismatch", std::memory_order_relaxed);
			return nullptr;
		}
		if (desc.SampleDesc.Count != 1u)
		{
			s.last_om_reject.store("msaa", std::memory_order_relaxed);
			return nullptr;
		}
		if (desc.ArraySize != 1u)
		{
			s.last_om_reject.store("array", std::memory_order_relaxed);
			return nullptr;
		}

		desc.MipLevels = 1u;
		desc.ArraySize = 2u;
		desc.BindFlags &= ~D3D11_BIND_UNORDERED_ACCESS; // RTV/DSV mirror only
		desc.MiscFlags = 0u;
		Microsoft::WRL::ComPtr<ID3D11Texture2D> arr;
		if (FAILED(s.device->CreateTexture2D(&desc, nullptr, &arr)))
		{
			s.last_om_reject.store("tex_create", std::memory_order_relaxed);
			return nullptr;
		}
		if (s.context)
		{
			s.context->CopySubresourceRegion(arr.Get(), 0u, 0u, 0u, 0u, tex, 0u, nullptr);
			s.context->CopySubresourceRegion(arr.Get(), 1u, 0u, 0u, 0u, tex, 0u, nullptr);
		}

		mirror_entry entry{};
		entry.native_tex = tex;
		entry.array_tex = arr;
		entry.is_depth = is_depth;
		auto [it, _] = s.tex_mirrors.emplace(tex, std::move(entry));
		s.array_tex_to_native[it->second.array_tex.Get()] = tex;
		return &it->second;
	}

	[[nodiscard]] inline ID3D11Texture2D* resolve_native_texture(ID3D11Texture2D* const tex) noexcept
	{
		auto& s = state();
		if (!tex) return nullptr;
		if (const auto it = s.array_tex_to_native.find(tex); it != s.array_tex_to_native.end())
			return it->second;
		return tex;
	}

	[[nodiscard]] inline ID3D11RenderTargetView* get_or_create_rtv_mirror(
		ID3D11RenderTargetView* const native_rtv, mirror_entry*& out_entry) noexcept
	{
		out_entry = nullptr;
		auto& s = state();
		if (!native_rtv || !s.device) return nullptr;

		Microsoft::WRL::ComPtr<ID3D11Resource> res;
		native_rtv->GetResource(&res);
		Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
		if (FAILED(res.As(&tex)) || !tex) return nullptr;
		auto* const entry = get_or_create_mirror(tex.Get(), false);
		if (!entry) return nullptr;

		D3D11_RENDER_TARGET_VIEW_DESC vdesc{};
		native_rtv->GetDesc(&vdesc);
		if (vdesc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || vdesc.Texture2D.MipSlice != 0u)
		{
			s.last_om_reject.store("rtv_dim_mip", std::memory_order_relaxed);
			return nullptr;
		}

		const std::uint32_t key = static_cast<std::uint32_t>(vdesc.Format);
		if (const auto it = entry->rtvs.find(key); it != entry->rtvs.end())
		{
			out_entry = entry;
			return it->second.Get();
		}

		D3D11_RENDER_TARGET_VIEW_DESC adesc{};
		adesc.Format = vdesc.Format;
		adesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
		adesc.Texture2DArray.MipSlice = vdesc.Texture2D.MipSlice;
		adesc.Texture2DArray.FirstArraySlice = 0u;
		adesc.Texture2DArray.ArraySize = 2u;

		Microsoft::WRL::ComPtr<ID3D11RenderTargetView> view;
		if (FAILED(s.device->CreateRenderTargetView(entry->array_tex.Get(), &adesc, &view)))
		{
			s.last_om_reject.store("rtv_create", std::memory_order_relaxed);
			return nullptr;
		}
		entry->rtvs[key] = view;
		s.mirrored_rtv_set.insert(view.Get());
		s.rtv_to_mirror[native_rtv] = view.Get();
		out_entry = entry;
		return view.Get();
	}

	[[nodiscard]] inline ID3D11DepthStencilView* get_or_create_dsv_mirror(
		ID3D11DepthStencilView* const native_dsv, mirror_entry*& out_entry) noexcept
	{
		out_entry = nullptr;
		auto& s = state();
		if (!native_dsv || !s.device) return nullptr;

		Microsoft::WRL::ComPtr<ID3D11Resource> res;
		native_dsv->GetResource(&res);
		Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
		if (FAILED(res.As(&tex)) || !tex) return nullptr;
		auto* const entry = get_or_create_mirror(tex.Get(), true);
		if (!entry) return nullptr;

		D3D11_DEPTH_STENCIL_VIEW_DESC vdesc{};
		native_dsv->GetDesc(&vdesc);
		if (vdesc.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D || vdesc.Texture2D.MipSlice != 0u)
		{
			s.last_om_reject.store("dsv_dim_mip", std::memory_order_relaxed);
			return nullptr;
		}

		const std::uint32_t key = static_cast<std::uint32_t>(vdesc.Format) | (static_cast<std::uint32_t>(vdesc.Flags) << 16u);
		if (const auto it = entry->dsvs.find(key); it != entry->dsvs.end())
		{
			out_entry = entry;
			return it->second.Get();
		}

		D3D11_DEPTH_STENCIL_VIEW_DESC adesc{};
		adesc.Format = vdesc.Format;
		adesc.Flags = vdesc.Flags;
		adesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
		adesc.Texture2DArray.MipSlice = vdesc.Texture2D.MipSlice;
		adesc.Texture2DArray.FirstArraySlice = 0u;
		adesc.Texture2DArray.ArraySize = 2u;

		Microsoft::WRL::ComPtr<ID3D11DepthStencilView> view;
		if (FAILED(s.device->CreateDepthStencilView(entry->array_tex.Get(), &adesc, &view)))
		{
			s.last_om_reject.store("dsv_create", std::memory_order_relaxed);
			return nullptr;
		}
		entry->dsvs[key] = view;
		s.mirrored_dsv_set.insert(view.Get());
		s.dsv_to_mirror[native_dsv] = view.Get();
		out_entry = entry;
		return view.Get();
	}

	inline bool on_om_set_render_targets(
		ID3D11DeviceContext* const context,
		const UINT rtv_count,
		ID3D11RenderTargetView* const* const raw_rtvs,
		ID3D11DepthStencilView* const raw_dsv,
		ID3D11RenderTargetView* const* const rtvs,
		ID3D11DepthStencilView* const dsv,
		std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT>& out_rtvs,
		ID3D11DepthStencilView*& out_dsv) noexcept
	{
		auto& s = state();
		if (!s.pair_active || s.active_eye > 1u) return false;
		s.om_calls.fetch_add(1, std::memory_order_relaxed);
		if (context != s.context)
		{
			s.last_om_reject.store("ctx_mismatch", std::memory_order_relaxed);
			return false;
		}

		// Flush any previously active stereo G-buffer/depth mirrors before switching targets.
		flush_active_mirrors(context, s.active_eye);

		if (dsv == nullptr || raw_dsv == nullptr)
		{
			s.last_om_reject.store("no_dsv", std::memory_order_relaxed);
			return false;
		}
		if (!s.pass_table_dumped && s.total_pairs_seen.load(std::memory_order_relaxed) == 2ull &&
			s.active_eye == 0u && s.pass_diag_count < s.pass_diag.size())
		{
			Microsoft::WRL::ComPtr<ID3D11Resource> d_res;
			dsv->GetResource(&d_res);
			Microsoft::WRL::ComPtr<ID3D11Texture2D> d_tex;
			D3D11_TEXTURE2D_DESC d_desc{};
			if (SUCCEEDED(d_res.As(&d_tex)) && d_tex)
			{
				d_tex->GetDesc(&d_desc);
				if (d_desc.Width == s.scene_width && d_desc.Height == s.scene_height)
				{
					state_t::pass_diag_entry e{};
					e.rtv_count = rtv_count;
					e.dsv_fmt = static_cast<UINT>(d_desc.Format);
					e.dsv_ptr = reinterpret_cast<std::uintptr_t>(raw_dsv);
					if (rtv_count > 0u && rtvs && rtvs[0])
					{
						D3D11_RENDER_TARGET_VIEW_DESC rv{};
						rtvs[0]->GetDesc(&rv);
						e.rtv0_fmt = static_cast<UINT>(rv.Format);
						e.rtv0_ptr = reinterpret_cast<std::uintptr_t>(raw_rtvs ? raw_rtvs[0] : rtvs[0]);
					}
					s.pass_diag[s.pass_diag_count++] = e;
				}
			}
		}
		if (rtv_count > D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)
			return false;
		if (rtv_count == 1u)
		{
			auto* const cur_rtv0 = (raw_rtvs && raw_rtvs[0]) ? raw_rtvs[0] : (rtvs ? rtvs[0] : nullptr);
			if (!cur_rtv0) return false;
			if (s.active_eye == 0u)
			{
				if (s.primary_scene_phase_done)
				{
					s.last_om_reject.store("post_primary_rtv", std::memory_order_relaxed);
					return false;
				}
				if (s.primary_scene_rtv == nullptr)
				{
					Microsoft::WRL::ComPtr<ID3D11Resource> r_res;
					rtvs[0]->GetResource(&r_res);
					Microsoft::WRL::ComPtr<ID3D11Texture2D> r_tex;
					D3D11_TEXTURE2D_DESC r_desc{};
					if (FAILED(r_res.As(&r_tex)) || !r_tex) return false;
					r_tex->GetDesc(&r_desc);
					if (r_desc.Width != s.scene_width || r_desc.Height != s.scene_height)
					{
						s.last_om_reject.store("size_mismatch", std::memory_order_relaxed);
						return false;
					}
					s.primary_scene_rtv = cur_rtv0;
				}
				else if (cur_rtv0 != s.primary_scene_rtv)
				{
					s.primary_scene_phase_done = true;
					s.last_om_reject.store("secondary_rtv", std::memory_order_relaxed);
					return false;
				}
			}
			else
			{
				if (s.eye1_primary_phase_done || s.primary_scene_rtv == nullptr)
					return false;
				if (cur_rtv0 != s.primary_scene_rtv)
				{
					s.eye1_primary_phase_done = true;
					return false;
				}
			}
		}

		const std::uint64_t pass_hash = hash_pass_targets(rtv_count, raw_rtvs, raw_dsv);
		if (s.active_eye == 1u)
		{
			const auto it = s.stereo_passes_done.find(pass_hash);
			if (it == s.stereo_passes_done.end())
				return false;
			const auto& pm = it->second;
			for (UINT i = 0; i < rtv_count; ++i)
			{
				if (!rtvs[i]) { out_rtvs[i] = nullptr; continue; }
				out_rtvs[i] = rtvs[i];
				auto* const src_entry = (i < pm.rtv_count) ? pm.rtvs[i] : nullptr;
				if (src_entry && src_entry->array_tex && src_entry->touched_this_frame && !src_entry->copied_eye1)
				{
					Microsoft::WRL::ComPtr<ID3D11Resource> res;
					rtvs[i]->GetResource(&res);
					Microsoft::WRL::ComPtr<ID3D11Texture2D> dst_tex;
					if (SUCCEEDED(res.As(&dst_tex)) && dst_tex)
					{
						context->CopySubresourceRegion(
							dst_tex.Get(), 0u, 0u, 0u, 0u,
							src_entry->array_tex.Get(), 1u, nullptr);
						src_entry->copied_eye1 = true;
						s.copies_eye1.fetch_add(1, std::memory_order_relaxed);
					}
				}
			}
			if (pm.dsv && pm.dsv->array_tex && pm.dsv->touched_this_frame && !pm.dsv->copied_eye1)
			{
				Microsoft::WRL::ComPtr<ID3D11Resource> res;
				dsv->GetResource(&res);
				Microsoft::WRL::ComPtr<ID3D11Texture2D> dst_tex;
				if (SUCCEEDED(res.As(&dst_tex)) && dst_tex)
				{
					context->CopySubresourceRegion(
						dst_tex.Get(), 0u, 0u, 0u, 0u,
						pm.dsv->array_tex.Get(), 1u, nullptr);
					pm.dsv->copied_eye1 = true;
					s.copies_eye1.fetch_add(1, std::memory_order_relaxed);
				}
			}
			out_dsv = dsv;
			s.active_rtv_count = 0;
			s.active_dsv_mirror = nullptr;
			s.in_mirrored_pass = true;
			return false; // keep Eye 1 native RTV/DSV bound while skipping instanced draws
		}

		// Eye 0: rewrite RTVs and DSV to Texture2DArray[2] mirrors.
		pass_mirrors pm{};
		pm.rtv_count = rtv_count;
		std::array<mirror_entry*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> entries{};
		for (UINT i = 0; i < rtv_count; ++i)
		{
			if (!rtvs[i]) { out_rtvs[i] = nullptr; continue; }
			auto* const m = get_or_create_rtv_mirror(rtvs[i], entries[i]);
			if (!m || !entries[i]) return false;
			out_rtvs[i] = m;
			pm.rtvs[i] = entries[i];
		}
		mirror_entry* d_entry{};
		auto* const md = get_or_create_dsv_mirror(dsv, d_entry);
		if (!md || !d_entry) return false;
		out_dsv = md;
		pm.dsv = d_entry;

		s.active_rtv_count = 0;
		for (UINT i = 0; i < rtv_count; ++i)
		{
			if (entries[i])
			{
				entries[i]->touched_this_frame = true;
				entries[i]->dirty_eye0 = true;
				s.active_rtv_mirrors[s.active_rtv_count++] = entries[i];
			}
			if (raw_rtvs && raw_rtvs[i])
				s.raw_rtvs_mirrored.insert(raw_rtvs[i]);
		}
		d_entry->touched_this_frame = true;
		d_entry->dirty_eye0 = true;
		s.active_dsv_mirror = d_entry;
		s.raw_dsvs_mirrored.insert(raw_dsv);
		s.stereo_passes_done[pass_hash] = pm;
		s.in_mirrored_pass = true;
		s.om_matched.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	[[nodiscard]] inline bool should_skip_clear_rtv(
		ID3D11DeviceContext* const context, ID3D11RenderTargetView* const view) noexcept
	{
		auto& s = state();
		return s.pair_active && s.active_eye == 1u && context == s.context && view &&
			(s.raw_rtvs_mirrored.find(view) != s.raw_rtvs_mirrored.end() ||
			 s.rtv_to_mirror.find(view) != s.rtv_to_mirror.end());
	}

	[[nodiscard]] inline bool should_skip_clear_dsv(
		ID3D11DeviceContext* const context, ID3D11DepthStencilView* const view) noexcept
	{
		auto& s = state();
		return s.pair_active && s.active_eye == 1u && context == s.context && view &&
			(s.raw_dsvs_mirrored.find(view) != s.raw_dsvs_mirrored.end() ||
			 s.dsv_to_mirror.find(view) != s.dsv_to_mirror.end());
	}

	[[nodiscard]] inline ID3D11RenderTargetView* get_existing_rtv_mirror(
		ID3D11DeviceContext* const context, ID3D11RenderTargetView* const view) noexcept
	{
		auto& s = state();
		if (!s.pair_active || s.active_eye != 0u || context != s.context || !view) return nullptr;
		if (const auto it = s.rtv_to_mirror.find(view); it != s.rtv_to_mirror.end())
			return it->second;
		return nullptr;
	}

	[[nodiscard]] inline ID3D11DepthStencilView* get_existing_dsv_mirror(
		ID3D11DeviceContext* const context, ID3D11DepthStencilView* const view) noexcept
	{
		auto& s = state();
		if (!s.pair_active || s.active_eye != 0u || context != s.context || !view) return nullptr;
		if (const auto it = s.dsv_to_mirror.find(view); it != s.dsv_to_mirror.end())
			return it->second;
		return nullptr;
	}

	[[nodiscard]] inline ID3D11VertexShader* get_or_create_stereo_vs(ID3D11VertexShader* const orig_vs) noexcept
	{
		auto& s = state();
		if (!orig_vs || !s.device) return nullptr;
		if (const auto it = s.vs_cache.find(orig_vs); it != s.vs_cache.end())
			return it->second.Get();
		if (s.vs_rejected.contains(orig_vs))
			return nullptr;

		UINT size = 0u;
		if (FAILED(orig_vs->GetPrivateData(d3d11::guid_shader_bytecode, &size, nullptr)) || size < 36u)
		{
			s.vs_rejected.insert(orig_vs);
			s.vs_failed.fetch_add(1, std::memory_order_relaxed);
			s.last_reject.store("no_bytecode", std::memory_order_relaxed);
			return nullptr;
		}
		std::vector<std::uint8_t> bytecode(size);
		if (FAILED(orig_vs->GetPrivateData(d3d11::guid_shader_bytecode, &size, bytecode.data())))
		{
			s.vs_rejected.insert(orig_vs);
			s.vs_failed.fetch_add(1, std::memory_order_relaxed);
			return nullptr;
		}

		std::vector<std::uint8_t> patched;
		dxbc_stereo_patcher::patch_stats pstats{};
		if (!dxbc_stereo_patcher::patch_vertex_shader_for_stereo(
			bytecode.data(), bytecode.size(), patched, &pstats))
		{
			s.vs_rejected.insert(orig_vs);
			s.vs_failed.fetch_add(1, std::memory_order_relaxed);
			s.last_reject.store(pstats.reject_reason ? pstats.reject_reason : "patch_fail", std::memory_order_relaxed);
			return nullptr;
		}

		Microsoft::WRL::ComPtr<ID3D11VertexShader> stereo_vs;
		if (FAILED(s.device->CreateVertexShader(patched.data(), patched.size(), nullptr, &stereo_vs)) || !stereo_vs)
		{
			s.vs_rejected.insert(orig_vs);
			s.vs_failed.fetch_add(1, std::memory_order_relaxed);
			s.last_reject.store("create_vs_fail", std::memory_order_relaxed);
			return nullptr;
		}
		s.vs_cache[orig_vs] = stereo_vs;
		s.vs_patched.fetch_add(1, std::memory_order_relaxed);
		return stereo_vs.Get();
	}

	// Returns true when DrawIndexed was handled (either instanced 2x on Eye 0 or skipped on Eye 1).
	[[nodiscard]] inline bool intercept_draw_indexed(
		ID3D11DeviceContext* const context,
		const UINT index_count,
		const UINT start_index_location,
		const INT base_vertex_location) noexcept
	{
		auto& s = state();
		if (!s.pair_active || !s.in_mirrored_pass || context != s.context)
			return false;

		if (s.active_eye == 1u)
		{
			// Mirror the exact eligibility check from Eye 0 so fallback draws still run on Eye 1.
			Microsoft::WRL::ComPtr<ID3D11GeometryShader> gs;
			Microsoft::WRL::ComPtr<ID3D11DomainShader> ds;
			context->GSGetShader(&gs, nullptr, nullptr);
			context->DSGetShader(&ds, nullptr, nullptr);
			if (gs || ds) return false;
			Microsoft::WRL::ComPtr<ID3D11VertexShader> orig_vs;
			context->VSGetShader(&orig_vs, nullptr, nullptr);
			if (!orig_vs || s.vs_cache.find(orig_vs.Get()) == s.vs_cache.end())
				return false;
			s.draws_skipped_eye1.fetch_add(1, std::memory_order_relaxed);
			return true;
		}

		if (s.active_eye != 0u) return false;

		// Skip instanced stereo if Hull/Domain/Geometry shaders are active.
		Microsoft::WRL::ComPtr<ID3D11GeometryShader> gs;
		Microsoft::WRL::ComPtr<ID3D11DomainShader> ds;
		context->GSGetShader(&gs, nullptr, nullptr);
		context->DSGetShader(&ds, nullptr, nullptr);
		if (gs || ds)
		{
			s.draws_fallback.fetch_add(1, std::memory_order_relaxed);
			return false;
		}

		Microsoft::WRL::ComPtr<ID3D11VertexShader> orig_vs;
		context->VSGetShader(&orig_vs, nullptr, nullptr);
		auto* const stereo_vs = get_or_create_stereo_vs(orig_vs.Get());
		if (!stereo_vs)
		{
			s.draws_fallback.fetch_add(1, std::memory_order_relaxed);
			return false;
		}

		Microsoft::WRL::ComPtr<ID3D11Buffer> prev_cb;
		context->VSGetConstantBuffers(13u, 1u, &prev_cb);
		ID3D11Buffer* const cb_ptr = s.stereo_cb.Get();
		context->VSSetShader(stereo_vs, nullptr, 0u);
		context->VSSetConstantBuffers(13u, 1u, &cb_ptr);
		context->DrawIndexedInstanced(index_count, 2u, start_index_location, base_vertex_location, 0u);
		ID3D11Buffer* const prev_ptr = prev_cb.Get();
		context->VSSetConstantBuffers(13u, 1u, &prev_ptr);
		context->VSSetShader(orig_vs.Get(), nullptr, 0u);
		s.draws_instanced.fetch_add(1, std::memory_order_relaxed);
		return true;
	}
} // namespace vr::single_pass_stereo
