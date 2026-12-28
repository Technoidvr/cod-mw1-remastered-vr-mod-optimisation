#include <std_include.hpp>

#include "eye_dlss_upscaler.hpp"
#include "dxbc_checksum.hpp"
#include "eye_motion_vectors.hpp"
#include "openxr_vulkan.hpp"
#include "render_tuning.hpp"
#include "component/command.hpp"
#include "component/console.hpp"
#include "game/dvars.hpp"
#include "game/game.hpp"
#include "launcher/vr_settings.hpp"
#include "launcher/vr_settings_config.hpp"
#include "loader/component_loader.hpp"

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

struct ID3D12Resource;

namespace vr::eye_dlss_upscaler
{
	namespace
	{
		constexpr unsigned int ngx_version_api = 0x0000015u;
		constexpr unsigned long long ngx_app_id = 231313132ULL; // NVIDIA public DLSS SDK sample AppId
		constexpr int ngx_result_success = 0x1;
		constexpr int ngx_feature_supersampling = 1;
		constexpr int ngx_engine_custom = 0;

		constexpr int ngx_dlss_flag_is_hdr = 1 << 0;
		constexpr int ngx_dlss_flag_mv_low_res = 1 << 1;
		constexpr int ngx_dlss_flag_depth_inverted = 1 << 3;
		constexpr int ngx_dlss_flag_auto_exposure = 1 << 6;

		constexpr const char* ngx_project_id = "8A2B1C4D-E5F6-4789-ABCD-0123456789AB";

		using ngx_result_t = int;

		struct ngx_handle
		{
			unsigned int id;
		};

		struct ngx_path_list_info
		{
			const wchar_t* const* path;
			unsigned int length;
		};

		struct ngx_logging_info
		{
			void* logging_callback;
			int minimum_logging_level;
			bool disable_other_logging_sinks;
		};

		struct ngx_feature_common_info
		{
			ngx_path_list_info path_list_info;
			void* internal_data;
			ngx_logging_info logging_info;
		};

		// Exact NVSDK_NGX_Parameter vtable layout from nvsdk_ngx_params.h (MSVC x64 ABI).
		struct ngx_parameter
		{
			virtual void Set(const char* in_name, unsigned long long in_value) = 0;
			virtual void Set(const char* in_name, float in_value) = 0;
			virtual void Set(const char* in_name, double in_value) = 0;
			virtual void Set(const char* in_name, unsigned int in_value) = 0;
			virtual void Set(const char* in_name, int in_value) = 0;
			virtual void Set(const char* in_name, ID3D11Resource* in_value) = 0;
			virtual void Set(const char* in_name, ID3D12Resource* in_value) = 0;
			virtual void Set(const char* in_name, void* in_value) = 0;

			virtual ngx_result_t Get(const char* in_name, unsigned long long* out_value) const = 0;
			virtual ngx_result_t Get(const char* in_name, float* out_value) const = 0;
			virtual ngx_result_t Get(const char* in_name, double* out_value) const = 0;
			virtual ngx_result_t Get(const char* in_name, unsigned int* out_value) const = 0;
			virtual ngx_result_t Get(const char* in_name, int* out_value) const = 0;
			virtual ngx_result_t Get(const char* in_name, ID3D11Resource** out_value) const = 0;
			virtual ngx_result_t Get(const char* in_name, ID3D12Resource** out_value) const = 0;
			virtual ngx_result_t Get(const char* in_name, void** out_value) const = 0;

			virtual void Reset() = 0;
		};

#if H2V_OPENXR_HEADERS_AVAILABLE
		enum ngx_resource_vk_type_t : int
		{
			ngx_resource_vk_type_imageview = 0,
			ngx_resource_vk_type_buffer = 1
		};

		struct ngx_imageview_info_vk
		{
			VkImageView image_view;
			VkImage image;
			VkImageSubresourceRange subresource_range;
			VkFormat format;
			unsigned int width;
			unsigned int height;
		};

		struct ngx_buffer_info_vk
		{
			VkBuffer buffer;
			unsigned int size_in_bytes;
		};

		struct ngx_resource_vk
		{
			union
			{
				ngx_imageview_info_vk image_view_info;
				ngx_buffer_info_vk buffer_info;
			} resource;
			ngx_resource_vk_type_t type;
			bool read_write;
		};
#endif

		// NGX _nvngx.dll C exports
		using pfn_d3d11_init_proj = ngx_result_t(__cdecl*)(const char*, int, const char*, const wchar_t*, ID3D11Device*, const ngx_feature_common_info*, unsigned int);
		using pfn_d3d11_init_ext = ngx_result_t(__cdecl*)(unsigned long long, const wchar_t*, ID3D11Device*, unsigned int, const ngx_parameter*);
		using pfn_d3d11_init = ngx_result_t(__cdecl*)(unsigned long long, const wchar_t*, ID3D11Device*, unsigned int);
		using pfn_d3d11_alloc_params = ngx_result_t(__cdecl*)(ngx_parameter**);
		using pfn_d3d11_get_cap_params = ngx_result_t(__cdecl*)(ngx_parameter**);
		using pfn_d3d11_destroy_params = ngx_result_t(__cdecl*)(ngx_parameter*);
		using pfn_d3d11_create_feature = ngx_result_t(__cdecl*)(ID3D11DeviceContext*, int, const ngx_parameter*, ngx_handle**);
		using pfn_d3d11_release_feature = ngx_result_t(__cdecl*)(ngx_handle*);
		using pfn_d3d11_evaluate_feature = ngx_result_t(__cdecl*)(ID3D11DeviceContext*, const ngx_handle*, const ngx_parameter*, void*);
		using pfn_d3d11_shutdown1 = ngx_result_t(__cdecl*)(ID3D11Device*);

#if H2V_OPENXR_HEADERS_AVAILABLE
		using pfn_vk_init_proj = ngx_result_t(__cdecl*)(const char*, int, const char*, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, const ngx_feature_common_info*, unsigned int);
		using pfn_vk_init_ext2 = ngx_result_t(__cdecl*)(unsigned long long, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, unsigned int, const ngx_parameter*);
		using pfn_vk_init_ext = ngx_result_t(__cdecl*)(unsigned long long, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice, unsigned int, const ngx_parameter*);
		using pfn_vk_alloc_params = ngx_result_t(__cdecl*)(ngx_parameter**);
		using pfn_vk_get_cap_params = ngx_result_t(__cdecl*)(ngx_parameter**);
		using pfn_vk_destroy_params = ngx_result_t(__cdecl*)(ngx_parameter*);
		using pfn_vk_create_feature1 = ngx_result_t(__cdecl*)(VkDevice, VkCommandBuffer, int, const ngx_parameter*, ngx_handle**);
		using pfn_vk_release_feature = ngx_result_t(__cdecl*)(ngx_handle*);
		using pfn_vk_evaluate_feature = ngx_result_t(__cdecl*)(VkCommandBuffer, const ngx_handle*, const ngx_parameter*, void*);
		using pfn_vk_shutdown1 = ngx_result_t(__cdecl*)(VkDevice);
#endif

		ngx_result_t seh_d3d11_init_call(pfn_d3d11_init_ext init_ext,
			pfn_d3d11_init_proj init_proj,
			pfn_d3d11_init init_basic,
			const char* proj_id,
			const wchar_t* dir_w,
			ID3D11Device* dev,
			const ngx_feature_common_info* common,
			unsigned int sdk_ver,
			DWORD* out_exc) noexcept
		{
			*out_exc = 0;
			__try
			{
				if (init_ext) return init_ext(ngx_app_id, dir_w, dev, sdk_ver, nullptr);
				if (init_proj) return init_proj(proj_id, ngx_engine_custom, "1.0", dir_w, dev, common, sdk_ver);
				if (init_basic) return init_basic(ngx_app_id, dir_w, dev, sdk_ver);
				return -1;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				*out_exc = GetExceptionCode();
				return -1;
			}
		}

		ngx_result_t seh_d3d11_create_call(pfn_d3d11_create_feature fn,
			ID3D11DeviceContext* ctx,
			int feat,
			const ngx_parameter* cp,
			ngx_handle** out_h,
			DWORD* out_exc) noexcept
		{
			*out_exc = 0;
			__try
			{
				return fn(ctx, feat, cp, out_h);
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				*out_exc = GetExceptionCode();
				return -1;
			}
		}

		ngx_result_t seh_d3d11_eval_call(pfn_d3d11_evaluate_feature fn,
			ID3D11DeviceContext* ctx,
			const ngx_handle* h,
			const ngx_parameter* ep,
			DWORD* out_exc) noexcept
		{
			*out_exc = 0;
			__try
			{
				return fn(ctx, h, ep, nullptr);
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				*out_exc = GetExceptionCode();
				return -1;
			}
		}

#if H2V_OPENXR_HEADERS_AVAILABLE
		ngx_result_t seh_vk_init_call(pfn_vk_init_ext2 init_ext2,
			pfn_vk_init_proj init_proj,
			pfn_vk_init_ext init_ext,
			const char* proj_id,
			const wchar_t* dir_w,
			VkInstance inst,
			VkPhysicalDevice pd,
			VkDevice dev,
			PFN_vkGetInstanceProcAddr gipa,
			PFN_vkGetDeviceProcAddr gdpa,
			const ngx_feature_common_info* common,
			unsigned int sdk_ver,
			DWORD* out_exc) noexcept
		{
			*out_exc = 0;
			__try
			{
				if (init_ext2) return init_ext2(ngx_app_id, dir_w, inst, pd, dev, gipa, gdpa, sdk_ver, nullptr);
				if (init_proj) return init_proj(proj_id, ngx_engine_custom, "1.0", dir_w, inst, pd, dev, gipa, gdpa, common, sdk_ver);
				if (init_ext) return init_ext(ngx_app_id, dir_w, inst, pd, dev, sdk_ver, nullptr);
				return -1;
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				*out_exc = GetExceptionCode();
				return -1;
			}
		}

		ngx_result_t seh_vk_create_call(pfn_vk_create_feature1 fn,
			VkDevice dev,
			VkCommandBuffer cmd,
			int feat,
			const ngx_parameter* cp,
			ngx_handle** out_h,
			DWORD* out_exc) noexcept
		{
			*out_exc = 0;
			__try
			{
				return fn(dev, cmd, feat, cp, out_h);
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				*out_exc = GetExceptionCode();
				return -1;
			}
		}

		ngx_result_t seh_vk_eval_call(pfn_vk_evaluate_feature fn,
			VkCommandBuffer cmd,
			const ngx_handle* h,
			const ngx_parameter* ep,
			DWORD* out_exc) noexcept
		{
			*out_exc = 0;
			__try
			{
				return fn(cmd, h, ep, nullptr);
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				*out_exc = GetExceptionCode();
				return -1;
			}
		}
#endif

		void log_dlss(const char* fmt, ...) noexcept
		{
			static std::mutex log_mtx;
			static bool truncated = false;
			const std::lock_guard lock(log_mtx);

			wchar_t exe_path[MAX_PATH]{};
			std::filesystem::path log_path = L"overlord_dlss.log";
			if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0)
				log_path = std::filesystem::path(exe_path).parent_path() / L"overlord_dlss.log";

			const wchar_t* mode = truncated ? L"a" : L"w";
			truncated = true;
			FILE* fp{};
			if (_wfopen_s(&fp, log_path.c_str(), mode) != 0 || !fp) return;
			va_list args{};
			va_start(args, fmt);
			std::vfprintf(fp, fmt, args);
			va_end(args);
			std::fputc('\n', fp);
			std::fclose(fp);
		}

		[[nodiscard]] std::filesystem::path exe_dir() noexcept
		{
			wchar_t exe_path[MAX_PATH]{};
			if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0)
				return std::filesystem::path(exe_path).parent_path();
			return std::filesystem::current_path();
		}

		[[nodiscard]] int map_quality(const int raw) noexcept
		{
			// Dvar: 0=Perf, 1=Balanced, 2=Quality (default), 3=UltraPerf, 4=DLAA (NGX enum 5)
			switch (std::clamp(raw, 0, 4))
			{
			case 0: return 0; // MaxPerf
			case 1: return 1; // Balanced
			case 2: return 2; // MaxQuality
			case 3: return 3; // UltraPerformance
			case 4: return 5; // DLAA
			default: return 2;
			}
		}

		[[nodiscard]] bool is_hdr_or_typeless_rgb11(const DXGI_FORMAT fmt) noexcept
		{
			return fmt == DXGI_FORMAT_R11G11B10_FLOAT ||
				fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ||
				fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS;
		}

		[[nodiscard]] bool needs_rgba16f_copy(const DXGI_FORMAT fmt) noexcept
		{
			switch (fmt)
			{
			case DXGI_FORMAT_R11G11B10_FLOAT:
			case DXGI_FORMAT_R16G16B16A16_TYPELESS:
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			case DXGI_FORMAT_B8G8R8A8_TYPELESS:
			case DXGI_FORMAT_R10G10B10A2_TYPELESS:
				return true;
			default:
				return false;
			}
		}

		struct rgba16f_converter
		{
			struct eye_target
			{
				Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
				Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
				std::uint32_t width{};
				std::uint32_t height{};
				void reset() noexcept
				{
					uav.Reset();
					tex.Reset();
					width = 0;
					height = 0;
				}
			};
			Microsoft::WRL::ComPtr<ID3D11Device> bound_device;
			Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader;
			std::array<eye_target, 2> eyes{};

			void reset() noexcept
			{
				for (auto& e : eyes) e.reset();
				shader.Reset();
				bound_device.Reset();
			}

			[[nodiscard]] ID3D11Texture2D* convert(const std::uint32_t eye,
				ID3D11Device* dev,
				ID3D11DeviceContext* ctx,
				ID3D11Texture2D* source,
				const D3D11_TEXTURE2D_DESC& src_desc) noexcept
			{
				if (eye > 1 || !dev || !ctx || !source || !src_desc.Width || !src_desc.Height)
					return nullptr;
				if (bound_device.Get() != dev)
					reset();
				if (!shader)
				{
					static constexpr char cs_source[] =
						"Texture2D<float4> g_src : register(t0);\n"
						"RWTexture2D<float4> g_dst : register(u0);\n"
						"[numthreads(8, 8, 1)]\n"
						"void main(uint3 dtid : SV_DispatchThreadID)\n"
						"{\n"
						"    uint w, h;\n"
						"    g_dst.GetDimensions(w, h);\n"
						"    if (dtid.x >= w || dtid.y >= h) return;\n"
						"    float3 c = g_src.Load(int3(dtid.xy, 0)).rgb;\n"
						"    c = (isnan(c) || isinf(c)) ? float3(0.0, 0.0, 0.0) : clamp(c, 0.0, 65000.0);\n"
						"    g_dst[dtid.xy] = float4(c, 1.0);\n"
						"}\n";
					Microsoft::WRL::ComPtr<ID3DBlob> cs_blob;
					Microsoft::WRL::ComPtr<ID3DBlob> err_blob;
					if (FAILED(vr::dxbc_checksum::compile_signed(cs_source, sizeof(cs_source) - 1,
						    "dlss_rgba16f_conv.hlsl", nullptr, nullptr, "main", "cs_5_0",
						    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs_blob, &err_blob)) ||
					    !cs_blob ||
					    FAILED(dev->CreateComputeShader(cs_blob->GetBufferPointer(), cs_blob->GetBufferSize(), nullptr, &shader)))
					{
						log_dlss("DLSS RGBA16F converter compute compile failed");
						reset();
						return nullptr;
					}
					bound_device = dev;
				}
				auto& target = eyes[eye];
				if (!target.tex || !target.uav || target.width != src_desc.Width || target.height != src_desc.Height)
				{
					target.reset();
					D3D11_TEXTURE2D_DESC dst{};
					dst.Width = src_desc.Width;
					dst.Height = src_desc.Height;
					dst.MipLevels = 1;
					dst.ArraySize = 1;
					dst.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
					dst.SampleDesc.Count = 1;
					dst.Usage = D3D11_USAGE_DEFAULT;
					dst.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
					if (FAILED(dev->CreateTexture2D(&dst, nullptr, &target.tex)) || !target.tex)
						return nullptr;
					D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
					uav_desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
					uav_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
					if (FAILED(dev->CreateUnorderedAccessView(target.tex.Get(), &uav_desc, &target.uav)) || !target.uav)
					{
						target.reset();
						return nullptr;
					}
					target.width = src_desc.Width;
					target.height = src_desc.Height;
				}

				DXGI_FORMAT srv_fmt = src_desc.Format;
				if (srv_fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS) srv_fmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
				else if (srv_fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS) srv_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
				else if (srv_fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS) srv_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
				else if (srv_fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS) srv_fmt = DXGI_FORMAT_R10G10B10A2_UNORM;

				D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
				srv_desc.Format = srv_fmt;
				srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				srv_desc.Texture2D.MipLevels = 1;
				Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> src_srv;
				if (FAILED(dev->CreateShaderResourceView(source, &srv_desc, &src_srv)) || !src_srv)
					return nullptr;

				const auto queue_guard = d3d11::acquire_gpu_queue_interop();
				ID3D11ShaderResourceView* old_srvs[1]{};
				ID3D11UnorderedAccessView* old_uavs[1]{};
				Microsoft::WRL::ComPtr<ID3D11ComputeShader> old_cs;
				ctx->CSGetShader(&old_cs, nullptr, nullptr);
				ctx->CSGetShaderResources(0, 1, old_srvs);
				ctx->CSGetUnorderedAccessViews(0, 1, old_uavs);

				ID3D11ShaderResourceView* srv_arr[1]{src_srv.Get()};
				ID3D11UnorderedAccessView* uav_arr[1]{target.uav.Get()};
				ctx->CSSetShader(shader.Get(), nullptr, 0);
				ctx->CSSetShaderResources(0, 1, srv_arr);
				ctx->CSSetUnorderedAccessViews(0, 1, uav_arr, nullptr);
				ctx->Dispatch((src_desc.Width + 7u) / 8u, (src_desc.Height + 7u) / 8u, 1u);

				ID3D11ShaderResourceView* null_srvs[1]{nullptr};
				ID3D11UnorderedAccessView* null_uavs[1]{nullptr};
				ctx->CSSetShaderResources(0, 1, null_srvs);
				ctx->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
				ctx->CSSetShader(old_cs.Get(), nullptr, 0);
				ctx->CSSetShaderResources(0, 1, old_srvs);
				ctx->CSSetUnorderedAccessViews(0, 1, old_uavs, nullptr);
				if (old_srvs[0]) old_srvs[0]->Release();
				if (old_uavs[0]) old_uavs[0]->Release();
				return target.tex.Get();
			}
		};

		[[nodiscard]] std::wstring read_reg_wstring(HKEY root, const wchar_t* subkey, const wchar_t* value_name) noexcept
		{
			DWORD size = 0;
			if (RegGetValueW(root, subkey, value_name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS ||
			    size <= sizeof(wchar_t))
			{
				return {};
			}
			std::wstring out(size / sizeof(wchar_t), L'\0');
			if (RegGetValueW(root, subkey, value_name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, out.data(), &size) != ERROR_SUCCESS)
			{
				return {};
			}
			while (!out.empty() && out.back() == L'\0')
				out.pop_back();
			return out;
		}

		struct ngx_loader
		{
			HMODULE mod{};
			bool attempted{};
			pfn_d3d11_init_proj d3d11_init_proj{};
			pfn_d3d11_init_ext d3d11_init_ext{};
			pfn_d3d11_init d3d11_init{};
			pfn_d3d11_alloc_params d3d11_alloc_params{};
			pfn_d3d11_get_cap_params d3d11_get_cap_params{};
			pfn_d3d11_destroy_params d3d11_destroy_params{};
			pfn_d3d11_create_feature d3d11_create_feature{};
			pfn_d3d11_release_feature d3d11_release_feature{};
			pfn_d3d11_evaluate_feature d3d11_evaluate_feature{};
			pfn_d3d11_shutdown1 d3d11_shutdown1{};
#if H2V_OPENXR_HEADERS_AVAILABLE
			pfn_vk_init_proj vk_init_proj{};
			pfn_vk_init_ext2 vk_init_ext2{};
			pfn_vk_init_ext vk_init_ext{};
			pfn_vk_alloc_params vk_alloc_params{};
			pfn_vk_get_cap_params vk_get_cap_params{};
			pfn_vk_destroy_params vk_destroy_params{};
			pfn_vk_create_feature1 vk_create_feature1{};
			pfn_vk_release_feature vk_release_feature{};
			pfn_vk_evaluate_feature vk_evaluate_feature{};
			pfn_vk_shutdown1 vk_shutdown1{};
#endif

			[[nodiscard]] bool ensure_loaded(std::atomic<const char*>& reason) noexcept
			{
				if (mod) return true;
				if (attempted) return false;
				attempted = true;

				const auto dir = exe_dir();
				std::array<std::filesystem::path, 4> candidates{};
				candidates[0] = dir / L"_nvngx.dll";
				if (const auto reg1 = read_reg_wstring(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore", L"NGXPath"); !reg1.empty())
					candidates[1] = std::filesystem::path(reg1) / L"_nvngx.dll";
				if (const auto reg2 = read_reg_wstring(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"FullPath"); !reg2.empty())
					candidates[2] = std::filesystem::path(reg2) / L"_nvngx.dll";
				candidates[3] = L"_nvngx.dll";

				std::filesystem::path loaded_path{};
				for (const auto& p : candidates)
				{
					if (p.empty()) continue;
					mod = LoadLibraryW(p.c_str());
					if (mod)
					{
						loaded_path = p;
						break;
					}
				}
				if (!mod)
				{
					reason.store("_nvngx.dll unavailable (NVIDIA RTX driver required)", std::memory_order_relaxed);
					log_dlss("_nvngx.dll not found beside overlord.exe or in NVIDIA NGXCore registry paths (err=%lu)", GetLastError());
					return false;
				}

				auto load = [this](auto& fn, const char* name) noexcept
				{
					fn = reinterpret_cast<std::decay_t<decltype(fn)>>(GetProcAddress(mod, name));
					return fn != nullptr;
				};
				(void)load(d3d11_init_proj, "NVSDK_NGX_D3D11_Init_with_ProjectID");
				(void)load(d3d11_init_ext, "NVSDK_NGX_D3D11_Init_Ext");
				(void)load(d3d11_init, "NVSDK_NGX_D3D11_Init");
				(void)load(d3d11_alloc_params, "NVSDK_NGX_D3D11_AllocateParameters");
				(void)load(d3d11_get_cap_params, "NVSDK_NGX_D3D11_GetCapabilityParameters");
				(void)load(d3d11_destroy_params, "NVSDK_NGX_D3D11_DestroyParameters");
				(void)load(d3d11_create_feature, "NVSDK_NGX_D3D11_CreateFeature");
				(void)load(d3d11_release_feature, "NVSDK_NGX_D3D11_ReleaseFeature");
				(void)load(d3d11_evaluate_feature, "NVSDK_NGX_D3D11_EvaluateFeature");
				(void)load(d3d11_shutdown1, "NVSDK_NGX_D3D11_Shutdown1");
#if H2V_OPENXR_HEADERS_AVAILABLE
				(void)load(vk_init_proj, "NVSDK_NGX_VULKAN_Init_with_ProjectID");
				(void)load(vk_init_ext2, "NVSDK_NGX_VULKAN_Init_Ext2");
				(void)load(vk_init_ext, "NVSDK_NGX_VULKAN_Init_Ext");
				(void)load(vk_alloc_params, "NVSDK_NGX_VULKAN_AllocateParameters");
				(void)load(vk_get_cap_params, "NVSDK_NGX_VULKAN_GetCapabilityParameters");
				(void)load(vk_destroy_params, "NVSDK_NGX_VULKAN_DestroyParameters");
				(void)load(vk_create_feature1, "NVSDK_NGX_VULKAN_CreateFeature1");
				(void)load(vk_release_feature, "NVSDK_NGX_VULKAN_ReleaseFeature");
				(void)load(vk_evaluate_feature, "NVSDK_NGX_VULKAN_EvaluateFeature");
				(void)load(vk_shutdown1, "NVSDK_NGX_VULKAN_Shutdown1");
#endif
				std::error_code fs_ec;
				const bool has_dlss_dll = std::filesystem::exists(dir / L"nvngx_dlss.dll", fs_ec);
				std::error_code ota_ec;
				const bool has_ota_dlss = std::filesystem::exists(L"C:\\ProgramData\\NVIDIA\\NGX\\models\\dlss", ota_ec);
				log_dlss("_nvngx.dll loaded from '%ls' (dlss_local=%d dlss_ota=%d d11=%d[proj=%d ext=%d init=%d] vk=%d[proj=%d ext2=%d ext=%d])",
					loaded_path.c_str(),
					has_dlss_dll ? 1 : 0,
					has_ota_dlss ? 1 : 0,
					(d3d11_create_feature && d3d11_evaluate_feature) ? 1 : 0,
					d3d11_init_proj ? 1 : 0,
					d3d11_init_ext ? 1 : 0,
					d3d11_init ? 1 : 0,
					(vk_create_feature1 && vk_evaluate_feature) ? 1 : 0,
					vk_init_proj ? 1 : 0,
					vk_init_ext2 ? 1 : 0,
					vk_init_ext ? 1 : 0);
				return true;
			}

			void unload() noexcept
			{
				if (mod)
				{
					FreeLibrary(mod);
					mod = nullptr;
				}
				attempted = false;
			}
		};

		struct eye_history
		{
			std::uint32_t rw{}, rh{}, dw{}, dh{};
			int quality{-1};
			int flags{0};
			std::uint64_t last_pair{};
			bool has_pair{};
			std::chrono::steady_clock::time_point last_time{};
			void reset() noexcept
			{
				rw = rh = dw = dh = 0;
				quality = -1;
				flags = 0;
				last_pair = 0;
				has_pair = false;
			}
		};

		struct d3d11_eye_state
		{
			ngx_handle* handle{};
			ngx_parameter* eval_params{};
			Microsoft::WRL::ComPtr<ID3D11Texture2D> output_tex;
			eye_history hist{};

			void reset(const ngx_loader& ngx) noexcept
			{
				if (handle && ngx.d3d11_release_feature)
					ngx.d3d11_release_feature(handle);
				handle = nullptr;
				if (eval_params && ngx.d3d11_destroy_params)
					ngx.d3d11_destroy_params(eval_params);
				eval_params = nullptr;
				output_tex.Reset();
				hist.reset();
			}
		};

		struct d3d11_backend
		{
			Microsoft::WRL::ComPtr<ID3D11Device> bound_dev;
			bool ngx_inited{};
			bool supported_checked{};
			bool supported{};
			bool faulted{};
			std::array<d3d11_eye_state, 2> eyes{};

			void reset(const ngx_loader& ngx) noexcept
			{
				for (auto& e : eyes) e.reset(ngx);
				if (ngx_inited && bound_dev && ngx.d3d11_shutdown1)
					ngx.d3d11_shutdown1(bound_dev.Get());
				ngx_inited = false;
				supported_checked = false;
				supported = false;
				faulted = false;
				bound_dev.Reset();
			}

			[[nodiscard]] bool ensure_init(ngx_loader& ngx, ID3D11Device* dev, std::atomic<const char*>& reason) noexcept
			{
				if (!ngx.ensure_loaded(reason)) return false;
				if ((!ngx.d3d11_init_ext && !ngx.d3d11_init_proj && !ngx.d3d11_init) ||
				    !ngx.d3d11_alloc_params || !ngx.d3d11_get_cap_params ||
				    !ngx.d3d11_create_feature || !ngx.d3d11_evaluate_feature)
				{
					reason.store("missing NGX D3D11 exports", std::memory_order_relaxed);
					return false;
				}
				if (bound_dev.Get() != dev)
					reset(ngx);
				if (faulted)
				{
					reason.store("DLSS D3D11 disabled after NGX fault", std::memory_order_relaxed);
					return false;
				}

				if (!ngx_inited)
				{
					const auto dir_w = exe_dir().wstring();
					const wchar_t* search_paths[1]{dir_w.c_str()};
					ngx_feature_common_info common{};
					common.path_list_info = {search_paths, 1};
					DWORD exc = 0;
					const ngx_result_t rc = seh_d3d11_init_call(ngx.d3d11_init_ext, ngx.d3d11_init_proj, ngx.d3d11_init,
						ngx_project_id, dir_w.c_str(), dev, &common, ngx_version_api, &exc);
					if (exc != 0)
					{
						faulted = true;
						reason.store("NGX D3D11 Init exception", std::memory_order_relaxed);
						log_dlss("NGX SEH exception 0x%08lX during D3D11 Init", exc);
						return false;
					}
					if (rc != ngx_result_success)
					{
						reason.store("NGX D3D11 Init failed (non-RTX or missing NGX)", std::memory_order_relaxed);
						log_dlss("NGX D3D11 Init failed rc=0x%08X", static_cast<unsigned int>(rc));
						return false;
					}
					bound_dev = dev;
					ngx_inited = true;
				}

				if (!supported_checked)
				{
					supported_checked = true;
					ngx_parameter* cap = nullptr;
					int avail = 0;
					if (ngx.d3d11_get_cap_params(&cap) == ngx_result_success && cap)
					{
						(void)cap->Get("SuperSampling.Available", &avail);
						if (ngx.d3d11_destroy_params) ngx.d3d11_destroy_params(cap);
					}
					supported = (avail != 0);
					log_dlss("NGX D3D11 SuperSampling.Available=%d", avail);
					if (!supported)
						reason.store("DLSS SuperSampling unavailable on this GPU", std::memory_order_relaxed);
				}
				return supported;
			}
		};

#if H2V_OPENXR_HEADERS_AVAILABLE
		struct vk_procs
		{
			PFN_vkCreateCommandPool create_command_pool{};
			PFN_vkDestroyCommandPool destroy_command_pool{};
			PFN_vkResetCommandPool reset_command_pool{};
			PFN_vkAllocateCommandBuffers allocate_command_buffers{};
			PFN_vkBeginCommandBuffer begin_command_buffer{};
			PFN_vkEndCommandBuffer end_command_buffer{};
			PFN_vkCmdPipelineBarrier cmd_pipeline_barrier{};
			PFN_vkCreateFence create_fence{};
			PFN_vkDestroyFence destroy_fence{};
			PFN_vkWaitForFences wait_for_fences{};
			PFN_vkResetFences reset_fences{};
			PFN_vkQueueSubmit queue_submit{};
			PFN_vkCreateImageView create_image_view{};
			PFN_vkDestroyImageView destroy_image_view{};

			[[nodiscard]] bool resolve(PFN_vkGetDeviceProcAddr gdpa, VkDevice dev) noexcept
			{
				auto load = [&](auto& fn, const char* name) noexcept
				{
					fn = reinterpret_cast<std::decay_t<decltype(fn)>>(gdpa(dev, name));
					return fn != nullptr;
				};
				return load(create_command_pool, "vkCreateCommandPool") &&
					load(destroy_command_pool, "vkDestroyCommandPool") &&
					load(reset_command_pool, "vkResetCommandPool") &&
					load(allocate_command_buffers, "vkAllocateCommandBuffers") &&
					load(begin_command_buffer, "vkBeginCommandBuffer") &&
					load(end_command_buffer, "vkEndCommandBuffer") &&
					load(cmd_pipeline_barrier, "vkCmdPipelineBarrier") &&
					load(create_fence, "vkCreateFence") &&
					load(destroy_fence, "vkDestroyFence") &&
					load(wait_for_fences, "vkWaitForFences") &&
					load(reset_fences, "vkResetFences") &&
					load(queue_submit, "vkQueueSubmit") &&
					load(create_image_view, "vkCreateImageView") &&
					load(destroy_image_view, "vkDestroyImageView");
			}
		};

		struct vk_cached_view
		{
			VkImage image{VK_NULL_HANDLE};
			VkFormat format{VK_FORMAT_UNDEFINED};
			VkImageView view{VK_NULL_HANDLE};
			void destroy(const vk_procs& vk, VkDevice dev) noexcept
			{
				if (view != VK_NULL_HANDLE && dev != VK_NULL_HANDLE && vk.destroy_image_view)
					vk.destroy_image_view(dev, view, nullptr);
				view = VK_NULL_HANDLE;
				image = VK_NULL_HANDLE;
				format = VK_FORMAT_UNDEFINED;
			}
			[[nodiscard]] VkImageView get_or_create(const vk_procs& vk, VkDevice dev, VkImage img, VkFormat fmt) noexcept
			{
				if (image == img && format == fmt && view != VK_NULL_HANDLE)
					return view;
				destroy(vk, dev);
				VkImageViewCreateInfo iv{};
				iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
				iv.image = img;
				iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
				iv.format = fmt;
				iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
				if (vk.create_image_view(dev, &iv, nullptr, &view) != VK_SUCCESS)
					return VK_NULL_HANDLE;
				image = img;
				format = fmt;
				return view;
			}
		};

		struct vk_eye_state
		{
			VkCommandPool cmd_pool{VK_NULL_HANDLE};
			VkCommandBuffer cmd_buf{VK_NULL_HANDLE};
			VkFence fence{VK_NULL_HANDLE};
			bool fence_submitted{};
			ngx_handle* handle{};
			ngx_parameter* eval_params{};
			Microsoft::WRL::ComPtr<ID3D11Texture2D> output_d11;
			vk_cached_view color_iv{}, depth_iv{}, mv_iv{}, out_iv{};
			eye_history hist{};

			void wait_fence(const vk_procs& vk, VkDevice dev) noexcept
			{
				if (dev != VK_NULL_HANDLE && fence != VK_NULL_HANDLE && fence_submitted && vk.wait_for_fences)
				{
					vk.wait_for_fences(dev, 1, &fence, VK_TRUE, 2'000'000'000ULL);
					fence_submitted = false;
				}
			}

			void reset(const ngx_loader& ngx, const vk_procs& vk, VkDevice dev) noexcept
			{
				wait_fence(vk, dev);
				if (handle && ngx.vk_release_feature) ngx.vk_release_feature(handle);
				handle = nullptr;
				if (eval_params && ngx.vk_destroy_params) ngx.vk_destroy_params(eval_params);
				eval_params = nullptr;
				color_iv.destroy(vk, dev);
				depth_iv.destroy(vk, dev);
				mv_iv.destroy(vk, dev);
				out_iv.destroy(vk, dev);
				output_d11.Reset();
				if (dev != VK_NULL_HANDLE)
				{
					if (fence != VK_NULL_HANDLE && vk.destroy_fence) vk.destroy_fence(dev, fence, nullptr);
					if (cmd_pool != VK_NULL_HANDLE && vk.destroy_command_pool) vk.destroy_command_pool(dev, cmd_pool, nullptr);
				}
				fence = VK_NULL_HANDLE;
				cmd_buf = VK_NULL_HANDLE;
				cmd_pool = VK_NULL_HANDLE;
				fence_submitted = false;
				hist.reset();
			}
		};

		struct vk_backend_state
		{
			HMODULE vk_mod{};
			vr::openxr::vulkan::binding binding{};
			Microsoft::WRL::ComPtr<ID3D11Device> bound_dev;
			vk_procs vk{};
			bool ngx_inited{};
			bool supported_checked{};
			bool supported{};
			bool faulted{};
			std::array<vk_eye_state, 2> eyes{};

			void reset(const ngx_loader& ngx) noexcept
			{
				for (auto& e : eyes) e.reset(ngx, vk, binding.device);
				if (ngx_inited && binding.device != VK_NULL_HANDLE && ngx.vk_shutdown1)
					ngx.vk_shutdown1(binding.device);
				ngx_inited = false;
				supported_checked = false;
				supported = false;
				faulted = false;
				binding = {};
				bound_dev.Reset();
			}

			[[nodiscard]] bool ensure_init(ngx_loader& ngx, ID3D11Device* dev,
				const vr::openxr::vulkan::binding& detected, std::atomic<const char*>& reason) noexcept
			{
				if (!ngx.ensure_loaded(reason)) return false;
				if ((!ngx.vk_init_proj && !ngx.vk_init_ext2 && !ngx.vk_init_ext) ||
				    !ngx.vk_alloc_params || !ngx.vk_get_cap_params ||
				    !ngx.vk_create_feature1 || !ngx.vk_evaluate_feature)
				{
					reason.store("missing NGX Vulkan exports", std::memory_order_relaxed);
					return false;
				}
				if (bound_dev.Get() != dev || binding.device != detected.device)
					reset(ngx);
				if (faulted)
				{
					reason.store("DLSS Vulkan disabled after NGX fault", std::memory_order_relaxed);
					return false;
				}

				if (!vk_mod)
				{
					vk_mod = GetModuleHandleW(L"vulkan-1.dll");
					if (!vk_mod) vk_mod = LoadLibraryW(L"vulkan-1.dll");
				}
				if (!vk_mod)
				{
					reason.store("vulkan-1.dll unavailable for NGX", std::memory_order_relaxed);
					return false;
				}
				const auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vk_mod, "vkGetInstanceProcAddr"));
				const auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetProcAddress(vk_mod, "vkGetDeviceProcAddr"));
				if (!gipa || !gdpa || !vk.resolve(gdpa, detected.device))
				{
					reason.store("failed to resolve Vulkan procs for NGX", std::memory_order_relaxed);
					return false;
				}

				binding = detected;
				bound_dev = dev;

				if (!ngx_inited)
				{
					const auto dir_w = exe_dir().wstring();
					const wchar_t* search_paths[1]{dir_w.c_str()};
					ngx_feature_common_info common{};
					common.path_list_info = {search_paths, 1};
					DWORD exc = 0;
					const ngx_result_t rc = seh_vk_init_call(ngx.vk_init_ext2, ngx.vk_init_proj, ngx.vk_init_ext,
						ngx_project_id, dir_w.c_str(), binding.instance, binding.physical, binding.device,
						gipa, gdpa, &common, ngx_version_api, &exc);
					if (exc != 0)
					{
						faulted = true;
						reason.store("NGX Vulkan Init exception", std::memory_order_relaxed);
						log_dlss("NGX SEH exception 0x%08lX during Vulkan Init", exc);
						return false;
					}
					if (rc != ngx_result_success)
					{
						reason.store("NGX Vulkan Init failed (non-RTX or missing NGX)", std::memory_order_relaxed);
						log_dlss("NGX Vulkan Init failed rc=0x%08X", static_cast<unsigned int>(rc));
						return false;
					}
					ngx_inited = true;
				}

				if (!supported_checked)
				{
					supported_checked = true;
					ngx_parameter* cap = nullptr;
					int avail = 0;
					if (ngx.vk_get_cap_params(&cap) == ngx_result_success && cap)
					{
						(void)cap->Get("SuperSampling.Available", &avail);
						if (ngx.vk_destroy_params) ngx.vk_destroy_params(cap);
					}
					supported = (avail != 0);
					log_dlss("NGX Vulkan SuperSampling.Available=%d", avail);
					if (!supported)
						reason.store("DLSS Vulkan SuperSampling unavailable on this GPU", std::memory_order_relaxed);
				}
				return supported;
			}
		};
#endif

		std::mutex dlss_mutex;
		ngx_loader ngx{};
		rgba16f_converter converter{};
		d3d11_backend d11_backend{};
#if H2V_OPENXR_HEADERS_AVAILABLE
		vk_backend_state vk_backend{};
#endif

		game::dvar_t* dlss_enabled_dvar{};
		game::dvar_t* dlss_quality_dvar{};
		std::atomic_bool alive{false};
		std::atomic_uint64_t dispatches{0};
		std::atomic_uint64_t failures{0};
		std::atomic<const char*> last_reason{"uninitialized"};

		[[nodiscard]] bool compute_reset(const eye_history& hist,
			const eye_motion_vectors::eye_inputs& mv_in,
			std::chrono::steady_clock::time_point now) noexcept
		{
			if (!hist.has_pair) return true;
			if (mv_in.pair_id <= hist.last_pair || (mv_in.pair_id - hist.last_pair) > 4u) return true;
			const auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(now - hist.last_time).count();
			return dt < 0 || dt > 1500;
		}
	}

	bool is_enabled() noexcept
	{
		return alive.load(std::memory_order_acquire) && dlss_enabled_dvar && dlss_enabled_dvar->current.enabled;
	}

	bool upscale_eye(const std::uint32_t eye,
		const d3d11::device_snapshot& graphics,
		ID3D11Texture2D* source,
		const std::uint32_t display_width,
		const std::uint32_t display_height,
		ID3D11Texture2D*& out_upscaled) noexcept
	{
		out_upscaled = nullptr;
		const bool enabled = is_enabled();
		eye_motion_vectors::set_consumer_required(eye_motion_vectors::mv_consumer::dlss, enabled);
		if (!enabled)
		{
			last_reason.store("disabled (vr_dlss = 0)", std::memory_order_relaxed);
			return false;
		}
		if (eye > 1u || !graphics.device || !graphics.context || !source || !display_width || !display_height)
		{
			last_reason.store("invalid input surface", std::memory_order_relaxed);
			return false;
		}

		D3D11_TEXTURE2D_DESC src_desc{};
		source->GetDesc(&src_desc);
		if (!src_desc.Width || !src_desc.Height) return false;

		eye_motion_vectors::eye_inputs mv_in{};
		if (!eye_motion_vectors::get_eye_inputs(eye, mv_in) || !mv_in.valid ||
		    !mv_in.motion_vectors || !mv_in.depth_r32)
		{
			last_reason.store("waiting for per-eye motion vectors", std::memory_order_relaxed);
			return false;
		}

		const std::lock_guard lock(dlss_mutex);
		ID3D11Texture2D* dlss_color = source;
		if (needs_rgba16f_copy(src_desc.Format))
		{
			dlss_color = converter.convert(eye, graphics.device.Get(), graphics.context.Get(), source, src_desc);
			if (!dlss_color)
			{
				failures.fetch_add(1, std::memory_order_relaxed);
				last_reason.store("RGBA16F conversion failed", std::memory_order_relaxed);
				return false;
			}
			dlss_color->GetDesc(&src_desc);
		}

		const bool hdr = is_hdr_or_typeless_rgb11(src_desc.Format);
		const int flags = ngx_dlss_flag_mv_low_res | ngx_dlss_flag_depth_inverted | (hdr ? (ngx_dlss_flag_is_hdr | ngx_dlss_flag_auto_exposure) : 0);
		int quality = map_quality(dlss_quality_dvar ? dlss_quality_dvar->current.integer : 2);
		if (src_desc.Width == display_width && src_desc.Height == display_height)
			quality = map_quality(4); // DLAA when 1:1 native
		const auto now = std::chrono::steady_clock::now();

		render_tuning::fsr3_render_width.store(src_desc.Width, std::memory_order_release);
		render_tuning::fsr3_render_height.store(src_desc.Height, std::memory_order_release);
		render_tuning::fsr3_display_width.store(display_width, std::memory_order_release);
		render_tuning::fsr3_jitter_active.store(true, std::memory_order_release);

#if H2V_OPENXR_HEADERS_AVAILABLE
		if (const auto detected = vr::openxr::vulkan::detect(graphics.device.Get()))
		{
			if (!vk_backend.ensure_init(ngx, graphics.device.Get(), detected, last_reason))
			{
				failures.fetch_add(1, std::memory_order_relaxed);
				return false;
			}

			auto& e = vk_backend.eyes[eye];
			auto* dev = vk_backend.binding.device;
			if (!e.handle || e.hist.rw != src_desc.Width || e.hist.rh != src_desc.Height ||
			    e.hist.dw != display_width || e.hist.dh != display_height ||
			    e.hist.quality != quality || e.hist.flags != flags)
			{
				e.reset(ngx, vk_backend.vk, dev);
				VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
				pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
				pi.queueFamilyIndex = vk_backend.binding.queue_family;
				if (vk_backend.vk.create_command_pool(dev, &pi, nullptr, &e.cmd_pool) != VK_SUCCESS)
					return false;
				VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
				ai.commandPool = e.cmd_pool;
				ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
				ai.commandBufferCount = 1;
				if (vk_backend.vk.allocate_command_buffers(dev, &ai, &e.cmd_buf) != VK_SUCCESS)
					return false;
				VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
				if (vk_backend.vk.create_fence(dev, &fi, nullptr, &e.fence) != VK_SUCCESS)
					return false;

				D3D11_TEXTURE2D_DESC out_desc{};
				out_desc.Width = display_width;
				out_desc.Height = display_height;
				out_desc.MipLevels = 1;
				out_desc.ArraySize = 1;
				out_desc.Format = src_desc.Format;
				out_desc.SampleDesc.Count = 1;
				out_desc.Usage = D3D11_USAGE_DEFAULT;
				out_desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
				if (FAILED(graphics.device->CreateTexture2D(&out_desc, nullptr, &e.output_d11)) || !e.output_d11)
					return false;
				Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
				D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
				ud.Format = out_desc.Format;
				ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				if (SUCCEEDED(graphics.device->CreateUnorderedAccessView(e.output_d11.Get(), &ud, &uav)))
				{
					const auto q = d3d11::acquire_gpu_queue_interop();
					const float zeros[4]{0.f, 0.f, 0.f, 1.f};
					graphics.context->ClearUnorderedAccessViewFloat(uav.Get(), zeros);
				}
				if (ngx.vk_alloc_params(&e.eval_params) != ngx_result_success || !e.eval_params)
					return false;
			}

			struct vk_surf { VkImage img{}; VkImageLayout layout{}; VkImageCreateInfo info{}; };
			auto query = [](ID3D11Texture2D* t, vk_surf& s) noexcept -> bool
			{
				Microsoft::WRL::ComPtr<IDXGIVkInteropSurface> surf;
				if (!t || FAILED(t->QueryInterface(IID_PPV_ARGS(&surf))) || !surf) return false;
				s.info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
				return SUCCEEDED(surf->GetVulkanImageInfo(&s.img, &s.layout, &s.info)) && s.img != VK_NULL_HANDLE;
			};
			{
				const auto q = d3d11::acquire_gpu_queue_interop();
				vk_backend.binding.interop->FlushRenderingCommands();
			}
			vk_surf col{}, dep{}, mvec{}, out{};
			if (!query(dlss_color, col) || !query(mv_in.depth_r32, dep) ||
			    !query(mv_in.motion_vectors, mvec) || !query(e.output_d11.Get(), out))
			{
				failures.fetch_add(1, std::memory_order_relaxed);
				return false;
			}

			const VkImageView cv = e.color_iv.get_or_create(vk_backend.vk, dev, col.img, col.info.format);
			const VkImageView dv = e.depth_iv.get_or_create(vk_backend.vk, dev, dep.img, dep.info.format);
			const VkImageView mv = e.mv_iv.get_or_create(vk_backend.vk, dev, mvec.img, mvec.info.format);
			const VkImageView ov = e.out_iv.get_or_create(vk_backend.vk, dev, out.img, out.info.format);
			if (!cv || !dv || !mv || !ov) return false;

			vk_backend.binding.interop->LockSubmissionQueue();
			e.wait_fence(vk_backend.vk, dev);
			vk_backend.vk.reset_fences(dev, 1, &e.fence);
			vk_backend.vk.reset_command_pool(dev, e.cmd_pool, 0);
			VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
			bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
			vk_backend.vk.begin_command_buffer(e.cmd_buf, &bi);

			if (!e.handle)
			{
				ngx_parameter* cp = nullptr;
				if (ngx.vk_alloc_params(&cp) == ngx_result_success && cp)
				{
					cp->Set("CreationNodeMask", 1u);
					cp->Set("VisibilityNodeMask", 1u);
					cp->Set("Width", src_desc.Width);
					cp->Set("Height", src_desc.Height);
					cp->Set("OutWidth", display_width);
					cp->Set("OutHeight", display_height);
					cp->Set("PerfQualityValue", quality);
					cp->Set("DLSS.Feature.Create.Flags", flags);
					cp->Set("DLSS.Enable.Output.Subrects", 0);
					DWORD create_exc = 0;
					const auto rc = seh_vk_create_call(ngx.vk_create_feature1, dev, e.cmd_buf, ngx_feature_supersampling, cp, &e.handle, &create_exc);
					ngx.vk_destroy_params(cp);
					if (create_exc != 0 || rc != ngx_result_success || !e.handle)
					{
						vk_backend.vk.end_command_buffer(e.cmd_buf);
						vk_backend.binding.interop->ReleaseSubmissionQueue();
						failures.fetch_add(1, std::memory_order_relaxed);
						if (create_exc != 0)
						{
							vk_backend.faulted = true;
							log_dlss("NGX SEH exception 0x%08lX during Vulkan CreateFeature1", create_exc);
							last_reason.store("NGX Vulkan CreateFeature1 exception", std::memory_order_relaxed);
						}
						else
						{
							log_dlss("NGX Vulkan CreateFeature1 failed rc=0x%08X", static_cast<unsigned int>(rc));
							last_reason.store("NGX Vulkan CreateFeature1 failed", std::memory_order_relaxed);
						}
						return false;
					}
					e.hist.rw = src_desc.Width;
					e.hist.rh = src_desc.Height;
					e.hist.dw = display_width;
					e.hist.dh = display_height;
					e.hist.quality = quality;
					e.hist.flags = flags;
				}
			}

			auto barrier = [](VkImage img, VkImageLayout oldl, VkImageLayout newl, VkAccessFlags sa, VkAccessFlags da) noexcept
			{
				VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
				b.srcAccessMask = sa;
				b.dstAccessMask = da;
				b.oldLayout = oldl;
				b.newLayout = newl;
				b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				b.image = img;
				b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
				return b;
			};
			std::array<VkImageMemoryBarrier, 4> pre{
				barrier(col.img, col.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT),
				barrier(dep.img, dep.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT),
				barrier(mvec.img, mvec.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT),
				barrier(out.img, out.layout, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT)
			};
			vk_backend.vk.cmd_pipeline_barrier(e.cmd_buf, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
				VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, static_cast<std::uint32_t>(pre.size()), pre.data());

			ngx_resource_vk r_col{{cv, col.img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, col.info.format, src_desc.Width, src_desc.Height}, ngx_resource_vk_type_imageview, false};
			ngx_resource_vk r_dep{{dv, dep.img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, dep.info.format, mv_in.width, mv_in.height}, ngx_resource_vk_type_imageview, false};
			ngx_resource_vk r_mv{{mv, mvec.img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, mvec.info.format, mv_in.width, mv_in.height}, ngx_resource_vk_type_imageview, false};
			ngx_resource_vk r_out{{ov, out.img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, out.info.format, display_width, display_height}, ngx_resource_vk_type_imageview, true};

			const bool rst = compute_reset(e.hist, mv_in, now);
			e.eval_params->Reset();
			e.eval_params->Set("Color", static_cast<void*>(&r_col));
			e.eval_params->Set("Output", static_cast<void*>(&r_out));
			e.eval_params->Set("Depth", static_cast<void*>(&r_dep));
			e.eval_params->Set("MotionVectors", static_cast<void*>(&r_mv));
			e.eval_params->Set("Jitter.Offset.X", mv_in.jitter_active ? mv_in.jitter_x : 0.0f);
			e.eval_params->Set("Jitter.Offset.Y", mv_in.jitter_active ? mv_in.jitter_y : 0.0f);
			e.eval_params->Set("Reset", rst ? 1 : 0);
			e.eval_params->Set("MV.Scale.X", static_cast<float>(src_desc.Width));
			e.eval_params->Set("MV.Scale.Y", static_cast<float>(src_desc.Height));
			e.eval_params->Set("Sharpness", 0.0f);
			e.eval_params->Set("DLSS.Render.Subrect.Dimensions.Width", src_desc.Width);
			e.eval_params->Set("DLSS.Render.Subrect.Dimensions.Height", src_desc.Height);
			e.eval_params->Set("DLSS.Pre.Exposure", 1.0f);
			e.eval_params->Set("DLSS.Exposure.Scale", 1.0f);

			DWORD eval_exc = 0;
			const auto eval_rc = seh_vk_eval_call(ngx.vk_evaluate_feature, e.cmd_buf, e.handle, e.eval_params, &eval_exc);

			std::array<VkImageMemoryBarrier, 4> post{
				barrier(col.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, col.layout, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT),
				barrier(dep.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, dep.layout, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT),
				barrier(mvec.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, mvec.layout, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT),
				barrier(out.img, VK_IMAGE_LAYOUT_GENERAL, out.layout, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_MEMORY_READ_BIT)
			};
			vk_backend.vk.cmd_pipeline_barrier(e.cmd_buf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
				VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, static_cast<std::uint32_t>(post.size()), post.data());
			vk_backend.vk.end_command_buffer(e.cmd_buf);

			VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
			si.commandBufferCount = 1;
			si.pCommandBuffers = &e.cmd_buf;
			if (vk_backend.vk.queue_submit(vk_backend.binding.queue, 1, &si, e.fence) == VK_SUCCESS)
				e.fence_submitted = true;
			vk_backend.binding.interop->ReleaseSubmissionQueue();

			if (eval_exc != 0 || eval_rc != ngx_result_success)
			{
				failures.fetch_add(1, std::memory_order_relaxed);
				if (eval_exc != 0)
				{
					vk_backend.faulted = true;
					log_dlss("NGX SEH exception 0x%08lX during Vulkan EvaluateFeature", eval_exc);
					last_reason.store("NGX Vulkan EvaluateFeature exception", std::memory_order_relaxed);
				}
				else
				{
					static bool logged_vk_eval_err = false;
					if (!logged_vk_eval_err)
					{
						logged_vk_eval_err = true;
						log_dlss("NGX Vulkan EvaluateFeature failed rc=0x%08X", static_cast<unsigned int>(eval_rc));
					}
					last_reason.store("NGX Vulkan EvaluateFeature failed", std::memory_order_relaxed);
				}
				return false;
			}
			e.hist.last_pair = mv_in.pair_id;
			e.hist.has_pair = true;
			e.hist.last_time = now;
			out_upscaled = e.output_d11.Get();
			dispatches.fetch_add(1, std::memory_order_relaxed);
			last_reason.store("active (DLSS Vulkan DXVK)", std::memory_order_relaxed);
			return true;
		}
#endif

		// Native D3D11 path
		if (!d11_backend.ensure_init(ngx, graphics.device.Get(), last_reason))
		{
			failures.fetch_add(1, std::memory_order_relaxed);
			return false;
		}

		auto& e = d11_backend.eyes[eye];
		if (!e.handle || e.hist.rw != src_desc.Width || e.hist.rh != src_desc.Height ||
		    e.hist.dw != display_width || e.hist.dh != display_height ||
		    e.hist.quality != quality || e.hist.flags != flags)
		{
			e.reset(ngx);
			D3D11_TEXTURE2D_DESC out_desc{};
			out_desc.Width = display_width;
			out_desc.Height = display_height;
			out_desc.MipLevels = 1;
			out_desc.ArraySize = 1;
			out_desc.Format = src_desc.Format;
			out_desc.SampleDesc.Count = 1;
			out_desc.Usage = D3D11_USAGE_DEFAULT;
			out_desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
			if (FAILED(graphics.device->CreateTexture2D(&out_desc, nullptr, &e.output_tex)) || !e.output_tex)
				return false;
			if (ngx.d3d11_alloc_params(&e.eval_params) != ngx_result_success || !e.eval_params)
				return false;

			ngx_parameter* cp = nullptr;
			if (ngx.d3d11_alloc_params(&cp) != ngx_result_success || !cp)
				return false;
			cp->Set("Width", src_desc.Width);
			cp->Set("Height", src_desc.Height);
			cp->Set("OutWidth", display_width);
			cp->Set("OutHeight", display_height);
			cp->Set("PerfQualityValue", quality);
			cp->Set("DLSS.Feature.Create.Flags", flags);
			cp->Set("DLSS.Enable.Output.Subrects", 0);
			DWORD create_exc = 0;
			ngx_result_t rc = -1;
			{
				const auto q = d3d11::acquire_gpu_queue_interop();
				rc = seh_d3d11_create_call(ngx.d3d11_create_feature, graphics.context.Get(), ngx_feature_supersampling, cp, &e.handle, &create_exc);
			}
			ngx.d3d11_destroy_params(cp);
			if (create_exc != 0 || rc != ngx_result_success || !e.handle)
			{
				e.reset(ngx);
				failures.fetch_add(1, std::memory_order_relaxed);
				if (create_exc != 0)
				{
					d11_backend.faulted = true;
					log_dlss("NGX SEH exception 0x%08lX during D3D11 CreateFeature", create_exc);
					last_reason.store("NGX D3D11 CreateFeature exception", std::memory_order_relaxed);
				}
				else
				{
					log_dlss("NGX D3D11 CreateFeature failed rc=0x%08X", static_cast<unsigned int>(rc));
					last_reason.store("NGX D3D11 CreateFeature failed", std::memory_order_relaxed);
				}
				return false;
			}
			e.hist.rw = src_desc.Width;
			e.hist.rh = src_desc.Height;
			e.hist.dw = display_width;
			e.hist.dh = display_height;
			e.hist.quality = quality;
			e.hist.flags = flags;
		}

		const bool rst = compute_reset(e.hist, mv_in, now);
		e.eval_params->Reset();
		e.eval_params->Set("Color", static_cast<ID3D11Resource*>(dlss_color));
		e.eval_params->Set("Output", static_cast<ID3D11Resource*>(e.output_tex.Get()));
		e.eval_params->Set("Depth", static_cast<ID3D11Resource*>(mv_in.depth_r32));
		e.eval_params->Set("MotionVectors", static_cast<ID3D11Resource*>(mv_in.motion_vectors));
		e.eval_params->Set("Jitter.Offset.X", mv_in.jitter_active ? mv_in.jitter_x : 0.0f);
		e.eval_params->Set("Jitter.Offset.Y", mv_in.jitter_active ? mv_in.jitter_y : 0.0f);
		e.eval_params->Set("Reset", rst ? 1 : 0);
		e.eval_params->Set("MV.Scale.X", static_cast<float>(src_desc.Width));
		e.eval_params->Set("MV.Scale.Y", static_cast<float>(src_desc.Height));
		e.eval_params->Set("Sharpness", 0.0f);
		e.eval_params->Set("DLSS.Render.Subrect.Dimensions.Width", src_desc.Width);
		e.eval_params->Set("DLSS.Render.Subrect.Dimensions.Height", src_desc.Height);
		e.eval_params->Set("DLSS.Pre.Exposure", 1.0f);
		e.eval_params->Set("DLSS.Exposure.Scale", 1.0f);

		DWORD eval_exc = 0;
		ngx_result_t eval_rc = -1;
		{
			const auto q = d3d11::acquire_gpu_queue_interop();
			eval_rc = seh_d3d11_eval_call(ngx.d3d11_evaluate_feature, graphics.context.Get(), e.handle, e.eval_params, &eval_exc);
		}
		if (eval_exc != 0 || eval_rc != ngx_result_success)
		{
			failures.fetch_add(1, std::memory_order_relaxed);
			if (eval_exc != 0)
			{
				d11_backend.faulted = true;
				log_dlss("NGX SEH exception 0x%08lX during D3D11 EvaluateFeature", eval_exc);
				last_reason.store("NGX D3D11 EvaluateFeature exception", std::memory_order_relaxed);
			}
			else
			{
				static bool logged_d11_eval_err = false;
				if (!logged_d11_eval_err)
				{
					logged_d11_eval_err = true;
					log_dlss("NGX D3D11 EvaluateFeature failed rc=0x%08X", static_cast<unsigned int>(eval_rc));
				}
				last_reason.store("NGX D3D11 EvaluateFeature failed", std::memory_order_relaxed);
			}
			return false;
		}

		e.hist.last_pair = mv_in.pair_id;
		e.hist.has_pair = true;
		e.hist.last_time = now;
		out_upscaled = e.output_tex.Get();
		dispatches.fetch_add(1, std::memory_order_relaxed);
		last_reason.store("active (DLSS D3D11)", std::memory_order_relaxed);
		return true;
	}

	class component final : public component_interface
	{
	public:
		void post_unpack() override
		{
			dlss_enabled_dvar = dvars::register_bool("vr_dlss", false, game::DVAR_FLAG_SAVED,
				"Experimental per-eye NVIDIA DLSS Super Resolution upscaling");
			dlss_quality_dvar = dvars::register_int("vr_dlssQuality", 2, 0, 4, game::DVAR_FLAG_SAVED,
				"DLSS quality preset: 0=Performance, 1=Balanced, 2=Quality, 3=UltraPerf, 4=DLAA");
			try
			{
				std::string profile = launcher_vr_settings::read_profile();
				const char* source_label = "read_profile";
				if (profile.empty())
				{
					const auto fallback = exe_dir() / L"overlord-mwr" / L"profile" / L"players2" / L"config.cfg";
					if (std::ifstream in(fallback, std::ios::binary); in.is_open())
					{
						profile.assign((std::istreambuf_iterator<char>(in)), {});
						source_label = "fallback_config";
					}
				}
				if (const auto raw_en = launcher_vr_settings::read_raw_setting(profile, "vr_dlss"))
				{
					const bool seeded = (*raw_en == "1" || *raw_en == "true" || *raw_en == "on");
					if (dlss_enabled_dvar)
						dlss_enabled_dvar->current.enabled = dlss_enabled_dvar->latched.enabled = seeded;
				}
				if (const auto raw_q = launcher_vr_settings::read_raw_setting(profile, "vr_dlssQuality"))
				{
					const int q = std::clamp(std::stoi(*raw_q), 0, 4);
					if (dlss_quality_dvar)
						dlss_quality_dvar->current.integer = dlss_quality_dvar->latched.integer = q;
				}
				log_dlss("MWR startup (%s, profile_bytes=%zu) vr_dlss=%d vr_dlssQuality=%d app_id=%llu",
					source_label,
					profile.size(),
					(dlss_enabled_dvar && dlss_enabled_dvar->current.enabled) ? 1 : 0,
					dlss_quality_dvar ? dlss_quality_dvar->current.integer : 2,
					ngx_app_id);
			}
			catch (const std::exception& e)
			{
				log_dlss("MWR startup seed exception: %s", e.what());
			}
			catch (...)
			{
				log_dlss("MWR startup seed unknown exception");
			}
			alive.store(true, std::memory_order_release);
			command::add("vr_dlss_status", []
			{
				console::info("[VR DLSS] enabled=%d dispatches=%llu failures=%llu reason=%s\n",
					is_enabled() ? 1 : 0, dispatches.load(), failures.load(), last_reason.load());
			});
		}

		void pre_destroy() override
		{
			alive.store(false, std::memory_order_release);
			eye_motion_vectors::set_consumer_required(eye_motion_vectors::mv_consumer::dlss, false);
			const std::lock_guard lock(dlss_mutex);
#if H2V_OPENXR_HEADERS_AVAILABLE
			vk_backend.reset(ngx);
#endif
			d11_backend.reset(ngx);
			converter.reset();
			ngx.unload();
		}
	};
}

REGISTER_COMPONENT(vr::eye_dlss_upscaler::component)
