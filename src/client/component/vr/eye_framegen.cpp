#include <std_include.hpp>

#include "eye_framegen.hpp"
#include "dxbc_checksum.hpp"
#include "eye_motion_vectors.hpp"
#include "render_tuning.hpp"
#include "component/command.hpp"
#include "component/console.hpp"
#include "game/dvars.hpp"
#include "game/game.hpp"
#include "launcher/vr_settings.hpp"
#include "launcher/vr_settings_config.hpp"
#include "loader/component_loader.hpp"

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <mutex>

namespace vr::eye_framegen
{
	namespace
	{
		struct alignas(16) extrap_cbuffer
		{
			std::uint32_t display_w;
			std::uint32_t display_h;
			std::uint32_t render_w;
			std::uint32_t render_h;
			float factor;
			std::uint32_t has_depth;
			float pad1;
			float pad2;
		};

		constexpr char extrap_cs_source[] = R"(
cbuffer Params : register(b0) {
    uint2 DisplaySize;
    uint2 RenderSize;
    float Factor;
    uint HasDepth;
    float _pad1;
    float _pad2;
};
Texture2D<float4> Color  : register(t0);
Texture2D<float2> Motion : register(t1);
Texture2D<float>  Depth  : register(t2);
RWTexture2D<float4> Output : register(u0);
SamplerState LinearClamp : register(s0);

int2 ClampRenderCoord(int2 p) {
    return clamp(p, int2(0, 0), int2(RenderSize) - 1);
}

float2 LoadClosestMotion(int2 center) {
    if (HasDepth == 0) {
        return Motion.Load(int3(ClampRenderCoord(center), 0));
    }
    int2 bestCoord = ClampRenderCoord(center);
    float bestDepth = Depth.Load(int3(bestCoord, 0));
    static const int2 offsets[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    [unroll]
    for (int k = 0; k < 4; ++k) {
        int2 c = ClampRenderCoord(center + offsets[k]);
        float d = Depth.Load(int3(c, 0));
        if (d > bestDepth) {
            bestDepth = d;
            bestCoord = c;
        }
    }
    return Motion.Load(int3(bestCoord, 0));
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= DisplaySize.x || id.y >= DisplaySize.y) return;
    float2 q = (float2(id.xy) + 0.5f) / float2(DisplaySize);
    float2 s = q;
    [unroll]
    for (int i = 0; i < 3; ++i) {
        int2 m = ClampRenderCoord(int2(s * float2(RenderSize)));
        float2 mv = LoadClosestMotion(m);
        s = q + Factor * mv;
    }
    float2 sc = saturate(s);
    if (HasDepth != 0) {
        int2 qc = ClampRenderCoord(int2(q * float2(RenderSize)));
        int2 sd = ClampRenderCoord(int2(sc * float2(RenderSize)));
        float dq = Depth.Load(int3(qc, 0));
        float ds = Depth.Load(int3(sd, 0));
        if (ds > dq * 1.15f + 1e-5f) {
            sc = q;
        }
    }
    float3 rgb = Color.SampleLevel(LinearClamp, sc, 0).rgb;
    rgb = (isnan(rgb) || isinf(rgb)) ? float3(0.0f, 0.0f, 0.0f) : rgb;
    Output[id.xy] = float4(rgb, 1.0f);
}
)";

#if H2V_OPENXR_HEADERS_AVAILABLE
		struct eye_cache
		{
			Microsoft::WRL::ComPtr<ID3D11Texture2D> cached_color;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cached_srv;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> extrap_output;
			Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> extrap_uav;
			std::uint32_t width{};
			std::uint32_t height{};
			DXGI_FORMAT color_fmt{DXGI_FORMAT_UNKNOWN};
			XrPosef prev_pose{};
			XrPosef curr_pose{};
			XrFovf fov{};
			bool has_prev{};
			bool valid{};

			void reset() noexcept
			{
				extrap_uav.Reset();
				extrap_output.Reset();
				cached_srv.Reset();
				cached_color.Reset();
				width = 0;
				height = 0;
				color_fmt = DXGI_FORMAT_UNKNOWN;
				has_prev = false;
				valid = false;
			}
		};

		[[nodiscard]] XrQuaternionf normalize_quat(const XrQuaternionf& q) noexcept
		{
			const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
			if (n > 1e-6f)
				return {q.x / n, q.y / n, q.z / n, q.w / n};
			return {0.f, 0.f, 0.f, 1.f};
		}

		[[nodiscard]] XrPosef extrapolate_pose(const XrPosef& prev, const XrPosef& curr, const float factor, const bool has_prev) noexcept
		{
			if (!has_prev || factor <= 0.0f)
				return curr;

			XrPosef out = curr;
			float dx = curr.position.x - prev.position.x;
			float dy = curr.position.y - prev.position.y;
			float dz = curr.position.z - prev.position.z;
			const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
			constexpr float max_step_m = 0.25f;
			const float pos_scale = (dist * factor > max_step_m && dist > 1e-6f)
				? (max_step_m / dist)
				: factor;
			out.position.x = curr.position.x + dx * pos_scale;
			out.position.y = curr.position.y + dy * pos_scale;
			out.position.z = curr.position.z + dz * pos_scale;

			XrQuaternionf q0 = normalize_quat(prev.orientation);
			XrQuaternionf q1 = normalize_quat(curr.orientation);
			float dot = q0.x * q1.x + q0.y * q1.y + q0.z * q1.z + q0.w * q1.w;
			if (dot < 0.0f)
			{
				q0 = {-q0.x, -q0.y, -q0.z, -q0.w};
				dot = -dot;
			}
			dot = std::clamp(dot, -1.0f, 1.0f);
			const float half_theta = std::acos(dot);
			const float theta = 2.0f * half_theta;
			constexpr float max_rot_rad = 12.0f * 3.14159265f / 180.0f;
			const float rot_factor = (theta * factor > max_rot_rad && theta > 1e-6f)
				? (max_rot_rad / theta)
				: factor;

			if (half_theta < 1e-4f)
			{
				out.orientation = normalize_quat({
					q0.x + (1.0f + rot_factor) * (q1.x - q0.x),
					q0.y + (1.0f + rot_factor) * (q1.y - q0.y),
					q0.z + (1.0f + rot_factor) * (q1.z - q0.z),
					q0.w + (1.0f + rot_factor) * (q1.w - q0.w)
				});
			}
			else
			{
				const float sin_ht = std::sin(half_theta);
				const float t = 1.0f + rot_factor;
				const float w0 = std::sin((1.0f - t) * half_theta) / sin_ht;
				const float w1 = std::sin(t * half_theta) / sin_ht;
				out.orientation = normalize_quat({
					w0 * q0.x + w1 * q1.x,
					w0 * q0.y + w1 * q1.y,
					w0 * q0.z + w1 * q1.z,
					w0 * q0.w + w1 * q1.w
				});
			}
			return out;
		}
#endif

		std::mutex fg_mutex;
		Microsoft::WRL::ComPtr<ID3D11Device> bound_device;
		Microsoft::WRL::ComPtr<ID3D11ComputeShader> extrap_cs;
		Microsoft::WRL::ComPtr<ID3D11Buffer> cbuffer;
		Microsoft::WRL::ComPtr<ID3D11SamplerState> linear_sampler;
#if H2V_OPENXR_HEADERS_AVAILABLE
		std::array<eye_cache, 2> eyes{};
#endif

		game::dvar_t* fg_enabled_dvar{};
		game::dvar_t* fg_factor_dvar{};
		game::dvar_t* fg_max_frames_dvar{};
		std::atomic_bool alive{false};
		std::atomic_uint64_t generated_frames{0};
		std::atomic_uint64_t fallbacks{0};
		std::atomic<const char*> last_reason{"disabled"};
		std::mutex fg_log_mutex;
		bool fg_log_opened{false};

		void write_log_line(const char* line) noexcept
		{
			const std::lock_guard lock(fg_log_mutex);
			FILE* f = nullptr;
			fopen_s(&f, "overlord_framegen.log", fg_log_opened ? "a" : "w");
			if (f)
			{
				fg_log_opened = true;
				std::fprintf(f, "[%llu] %s\n", static_cast<unsigned long long>(GetTickCount64()), line);
				std::fclose(f);
			}
		}

		void reset_gpu_locked() noexcept
		{
#if H2V_OPENXR_HEADERS_AVAILABLE
			for (auto& e : eyes) e.reset();
#endif
			linear_sampler.Reset();
			cbuffer.Reset();
			extrap_cs.Reset();
			bound_device.Reset();
		}

		[[nodiscard]] bool ensure_gpu_locked(ID3D11Device* dev) noexcept
		{
			if (bound_device.Get() == dev && extrap_cs && cbuffer && linear_sampler)
				return true;
			reset_gpu_locked();
			if (!dev) return false;

			Microsoft::WRL::ComPtr<ID3DBlob> cs_blob;
			Microsoft::WRL::ComPtr<ID3DBlob> err_blob;
			if (FAILED(vr::dxbc_checksum::compile_signed(extrap_cs_source, sizeof(extrap_cs_source) - 1,
				    "vr_framegen_extrap.hlsl", nullptr, nullptr, "main", "cs_5_0",
				    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs_blob, &err_blob)) ||
			    !cs_blob ||
			    FAILED(dev->CreateComputeShader(cs_blob->GetBufferPointer(), cs_blob->GetBufferSize(), nullptr, &extrap_cs)))
			{
				last_reason.store("framegen shader compile failed", std::memory_order_relaxed);
				return false;
			}

			D3D11_BUFFER_DESC cbd{};
			cbd.ByteWidth = sizeof(extrap_cbuffer);
			cbd.Usage = D3D11_USAGE_DEFAULT;
			cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			if (FAILED(dev->CreateBuffer(&cbd, nullptr, &cbuffer)))
			{
				reset_gpu_locked();
				return false;
			}

			D3D11_SAMPLER_DESC sd{};
			sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
			sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
			sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			sd.MaxLOD = D3D11_FLOAT32_MAX;
			if (FAILED(dev->CreateSamplerState(&sd, &linear_sampler)))
			{
				reset_gpu_locked();
				return false;
			}

			bound_device = dev;
			return true;
		}
	}

	bool active() noexcept
	{
		const bool aer = render_tuning::alternate_eye.load(std::memory_order_acquire);
		const bool en = alive.load(std::memory_order_acquire) &&
			fg_enabled_dvar && fg_enabled_dvar->current.enabled && !aer;
		eye_motion_vectors::set_consumer_required(eye_motion_vectors::mv_consumer::framegen, en);
		if (!en)
			last_reason.store(aer ? "blocked by AER" : "disabled (vr_frameGen = 0)", std::memory_order_relaxed);
		else
			last_reason.store("active (Async OpenXR 90/120Hz ATW)", std::memory_order_relaxed);
		return en;
	}

	int max_generated_frames() noexcept
	{
		return std::clamp(fg_max_frames_dvar ? fg_max_frames_dvar->current.integer : 4, 1, 5);
	}

	const char* last_reason_str() noexcept
	{
		const char* r = last_reason.load(std::memory_order_relaxed);
		return r ? r : "unknown";
	}

	void log_event(const char* message) noexcept
	{
		if (message && *message)
			write_log_line(message);
	}

	void log_async_stats(const double xr_fps,
		const double real_fps,
		const double gen_fps,
		const std::uint64_t real_total,
		const std::uint64_t gen_total) noexcept
	{
		char buf[256]{};
		std::snprintf(buf, sizeof(buf),
			"xrFps=%.1f realFps=%.1f genFps=%.1f totalReal=%llu totalGen=%llu reason=%s",
			xr_fps, real_fps, gen_fps,
			static_cast<unsigned long long>(real_total),
			static_cast<unsigned long long>(gen_total),
			last_reason_str());
		write_log_line(buf);
	}

#if H2V_OPENXR_HEADERS_AVAILABLE
	void record_real_eye(const std::uint32_t eye,
		const d3d11::device_snapshot& graphics,
		ID3D11Texture2D* final_color,
		const XrPosef& pose,
		const XrFovf& fov) noexcept
	{
		if (eye > 1u || !graphics.device || !graphics.context || !final_color)
			return;
		D3D11_TEXTURE2D_DESC src_desc{};
		final_color->GetDesc(&src_desc);
		if (!src_desc.Width || !src_desc.Height)
			return;

		const std::lock_guard lock(fg_mutex);
		if (!ensure_gpu_locked(graphics.device.Get()))
			return;

		auto& e = eyes[eye];
		if (!e.cached_color || !e.cached_srv || !e.extrap_output || !e.extrap_uav ||
		    e.width != src_desc.Width || e.height != src_desc.Height || e.color_fmt != src_desc.Format)
		{
			e.reset();
			D3D11_TEXTURE2D_DESC cd = src_desc;
			cd.MipLevels = 1;
			cd.ArraySize = 1;
			cd.SampleDesc.Count = 1;
			cd.Usage = D3D11_USAGE_DEFAULT;
			cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			cd.MiscFlags = 0;
			if (FAILED(graphics.device->CreateTexture2D(&cd, nullptr, &e.cached_color)) || !e.cached_color)
				return;

			DXGI_FORMAT srv_fmt = cd.Format;
			if (srv_fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS) srv_fmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
			else if (srv_fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS) srv_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
			else if (srv_fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS) srv_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
			else if (srv_fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS) srv_fmt = DXGI_FORMAT_R10G10B10A2_UNORM;

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = srv_fmt;
			sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			sd.Texture2D.MipLevels = 1;
			if (FAILED(graphics.device->CreateShaderResourceView(e.cached_color.Get(), &sd, &e.cached_srv)) || !e.cached_srv)
			{
				e.reset();
				return;
			}

			D3D11_TEXTURE2D_DESC od{};
			od.Width = src_desc.Width;
			od.Height = src_desc.Height;
			od.MipLevels = 1;
			od.ArraySize = 1;
			od.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			od.SampleDesc.Count = 1;
			od.Usage = D3D11_USAGE_DEFAULT;
			od.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			if (FAILED(graphics.device->CreateTexture2D(&od, nullptr, &e.extrap_output)) || !e.extrap_output)
			{
				e.reset();
				return;
			}

			D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
			ud.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			if (FAILED(graphics.device->CreateUnorderedAccessView(e.extrap_output.Get(), &ud, &e.extrap_uav)) || !e.extrap_uav)
			{
				e.reset();
				return;
			}

			e.width = src_desc.Width;
			e.height = src_desc.Height;
			e.color_fmt = src_desc.Format;
		}

		{
			const auto queue = d3d11::acquire_gpu_queue_interop();
			graphics.context->CopySubresourceRegion(e.cached_color.Get(), 0, 0, 0, 0, final_color, 0, nullptr);
		}
		if (e.valid)
		{
			e.prev_pose = e.curr_pose;
			e.has_prev = true;
		}
		e.curr_pose = pose;
		e.fov = fov;
		e.valid = true;
	}

	bool generate_eye(const std::uint32_t eye,
		const d3d11::device_snapshot& graphics,
		const float step_fraction,
		ID3D11Texture2D*& out_texture,
		XrPosef& out_pose,
		XrFovf& out_fov) noexcept
	{
		out_texture = nullptr;
		if (eye > 1u || !graphics.device || !graphics.context)
			return false;

		const std::lock_guard lock(fg_mutex);
		auto& e = eyes[eye];
		if (!e.valid || !e.cached_color || !e.cached_srv || !e.extrap_output || !e.extrap_uav || !ensure_gpu_locked(graphics.device.Get()))
			return false;

		const float lead_scale = fg_factor_dvar ? (fg_factor_dvar->current.value * 2.0f) : 1.0f;
		const float effective_factor = std::clamp(step_fraction * lead_scale, 0.0f, 1.5f);
		out_pose = extrapolate_pose(e.prev_pose, e.curr_pose, effective_factor, e.has_prev);
		out_fov = e.fov;

		eye_motion_vectors::eye_inputs mv_in{};
		if (!eye_motion_vectors::get_eye_inputs(eye, mv_in) || !mv_in.valid || !mv_in.motion_vectors_srv || !mv_in.width || !mv_in.height)
		{
			out_texture = e.cached_color.Get();
			fallbacks.fetch_add(1, std::memory_order_relaxed);
			last_reason.store("pose-only fallback (awaiting MVs)", std::memory_order_relaxed);
			return true;
		}

		const std::uint32_t has_depth = mv_in.depth_srv ? 1u : 0u;
		const extrap_cbuffer params{e.width, e.height, mv_in.width, mv_in.height, effective_factor, has_depth, 0.f, 0.f};
		{
			const auto queue = d3d11::acquire_gpu_queue_interop();
			auto* ctx = graphics.context.Get();
			ctx->UpdateSubresource(cbuffer.Get(), 0, nullptr, &params, 0, 0);

			ID3D11ComputeShader* old_cs{};
			ID3D11Buffer* old_cb{};
			ID3D11SamplerState* old_samp{};
			ID3D11ShaderResourceView* old_srvs[3]{};
			ID3D11UnorderedAccessView* old_uav{};
			ctx->CSGetShader(&old_cs, nullptr, nullptr);
			ctx->CSGetConstantBuffers(0, 1, &old_cb);
			ctx->CSGetSamplers(0, 1, &old_samp);
			ctx->CSGetShaderResources(0, 3, old_srvs);
			ctx->CSGetUnorderedAccessViews(0, 1, &old_uav);

			ID3D11Buffer* cb_arr[1]{cbuffer.Get()};
			ID3D11SamplerState* samp_arr[1]{linear_sampler.Get()};
			ID3D11ShaderResourceView* srv_arr[3]{e.cached_srv.Get(), mv_in.motion_vectors_srv, mv_in.depth_srv};
			ID3D11UnorderedAccessView* uav_arr[1]{e.extrap_uav.Get()};
			ctx->CSSetShader(extrap_cs.Get(), nullptr, 0);
			ctx->CSSetConstantBuffers(0, 1, cb_arr);
			ctx->CSSetSamplers(0, 1, samp_arr);
			ctx->CSSetShaderResources(0, 3, srv_arr);
			ctx->CSSetUnorderedAccessViews(0, 1, uav_arr, nullptr);
			ctx->Dispatch((e.width + 7u) / 8u, (e.height + 7u) / 8u, 1u);

			ID3D11ShaderResourceView* null_srvs[3]{nullptr, nullptr, nullptr};
			ID3D11UnorderedAccessView* null_uav[1]{nullptr};
			ctx->CSSetShaderResources(0, 3, null_srvs);
			ctx->CSSetUnorderedAccessViews(0, 1, null_uav, nullptr);
			ctx->CSSetShader(old_cs, nullptr, 0);
			ctx->CSSetConstantBuffers(0, 1, &old_cb);
			ctx->CSSetSamplers(0, 1, &old_samp);
			ctx->CSSetShaderResources(0, 3, old_srvs);
			ctx->CSSetUnorderedAccessViews(0, 1, &old_uav, nullptr);
			if (old_cs) old_cs->Release();
			if (old_cb) old_cb->Release();
			if (old_samp) old_samp->Release();
			if (old_srvs[0]) old_srvs[0]->Release();
			if (old_srvs[1]) old_srvs[1]->Release();
			if (old_srvs[2]) old_srvs[2]->Release();
			if (old_uav) old_uav->Release();
		}

		out_texture = e.extrap_output.Get();
		if (eye == 0u)
			generated_frames.fetch_add(1, std::memory_order_relaxed);
		last_reason.store("active (Depth+MV multi-slice + OpenXR SLERP)", std::memory_order_relaxed);
		return true;
	}
#endif

	class component final : public component_interface
	{
	public:
		void post_unpack() override
		{
			fg_enabled_dvar = dvars::register_bool("vr_frameGen", false, game::DVAR_FLAG_SAVED,
				"Experimental VR Frame Generation (Async OpenXR 90/120Hz ATW)");
			fg_factor_dvar = dvars::register_float("vr_frameGenFactor", 0.5f, 0.0f, 1.0f, game::DVAR_FLAG_SAVED,
				"VR Frame Generation motion extrapolation lead factor (0.0 - 1.0, default 0.5)");
			fg_max_frames_dvar = dvars::register_int("vr_frameGenMaxFrames", 4, 1, 5, game::DVAR_FLAG_SAVED,
				"Max generated frames per real frame for async multi-frame VR FrameGen (1=2x, 2=3x, 4=5x, 5=6x)");
			try
			{
				const auto profile = launcher_vr_settings::read_profile();
				if (const auto raw_en = launcher_vr_settings::read_raw_setting(profile, "vr_frameGen"))
				{
					const bool seeded = (*raw_en == "1" || *raw_en == "true" || *raw_en == "on");
					if (fg_enabled_dvar)
						fg_enabled_dvar->current.enabled = fg_enabled_dvar->latched.enabled = seeded;
				}
			}
			catch (...)
			{
			}
			alive.store(true, std::memory_order_release);
			command::add("vr_framegen_status", []
			{
				console::info("[VR FrameGen] active=%d generated=%llu fallbacks=%llu reason=%s\n",
					active() ? 1 : 0, generated_frames.load(), fallbacks.load(), last_reason.load());
			});
		}

		void pre_destroy() override
		{
			alive.store(false, std::memory_order_release);
			eye_motion_vectors::set_consumer_required(eye_motion_vectors::mv_consumer::framegen, false);
			const std::lock_guard lock(fg_mutex);
			reset_gpu_locked();
		}
	};
}

REGISTER_COMPONENT(vr::eye_framegen::component)
