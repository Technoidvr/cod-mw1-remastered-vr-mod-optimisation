#include <std_include.hpp>

#include "eye_fsr3_upscaler.hpp"
#include "eye_fsr3_upscaler_shared.hpp"
#include "dxbc_checksum.hpp"
#include "render_tuning.hpp"
#include "component/command.hpp"
#include "component/console.hpp"
#include "component/dxvk_runtime.hpp"
#include "game/dvars.hpp"
#include "game/game.hpp"
#include "launcher/vr_settings.hpp"
#include "launcher/vr_settings_config.hpp"
#include "loader/component_loader.hpp"

#include "../../../../deps/ffx_api/api/include/dx12/ffx_api_dx12.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>

namespace vr::eye_fsr3_upscaler
{
	namespace
	{
		using pfn_d3d12_create_device = HRESULT(WINAPI*)(IUnknown* adapter,
			D3D_FEATURE_LEVEL min_feature_level,
			REFIID riid,
			void** pp_device);

		[[nodiscard]] DXGI_FORMAT map_uav_safe_color_format(const DXGI_FORMAT fmt, bool& out_hdr) noexcept
		{
			out_hdr = false;
			switch (fmt)
			{
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
				return DXGI_FORMAT_R8G8B8A8_UNORM;
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_TYPELESS:
				return DXGI_FORMAT_B8G8R8A8_UNORM;
			case DXGI_FORMAT_R10G10B10A2_UNORM:
			case DXGI_FORMAT_R10G10B10A2_TYPELESS:
				return DXGI_FORMAT_R10G10B10A2_UNORM;
			case DXGI_FORMAT_R16G16B16A16_FLOAT:
			case DXGI_FORMAT_R16G16B16A16_TYPELESS:
				out_hdr = true;
				return DXGI_FORMAT_R16G16B16A16_FLOAT;
			case DXGI_FORMAT_R11G11B10_FLOAT:
				out_hdr = true;
				return DXGI_FORMAT_R16G16B16A16_FLOAT;
			default:
				return DXGI_FORMAT_UNKNOWN;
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

			std::mutex mutex;
			Microsoft::WRL::ComPtr<ID3D11Device> bound_device;
			Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader;
			std::array<eye_target, 2> eyes{};

			void reset_locked() noexcept
			{
				for (auto& e : eyes)
					e.reset();
				shader.Reset();
				bound_device.Reset();
			}

			void reset() noexcept
			{
				const std::lock_guard lock(mutex);
				reset_locked();
			}

			[[nodiscard]] ID3D11Texture2D* convert(const std::uint32_t eye,
				const d3d11::device_snapshot& graphics,
				ID3D11Texture2D* source,
				const D3D11_TEXTURE2D_DESC& src_desc) noexcept
			{
				if (eye > 1 || !graphics.device || !graphics.context || !source ||
				    !src_desc.Width || !src_desc.Height)
				{
					return nullptr;
				}

				const std::lock_guard lock(mutex);
				auto* dev = graphics.device.Get();
				auto* ctx = graphics.context.Get();
				if (bound_device.Get() != dev)
					reset_locked();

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
					if (FAILED(vr::dxbc_checksum::compile_signed(cs_source,
						    sizeof(cs_source) - 1,
						    "fsr3_rgba16f_conv.hlsl",
						    nullptr,
						    nullptr,
						    "main",
						    "cs_5_0",
						    D3DCOMPILE_OPTIMIZATION_LEVEL3,
						    0,
						    &cs_blob,
						    &err_blob)) ||
					    !cs_blob ||
					    FAILED(dev->CreateComputeShader(
						    cs_blob->GetBufferPointer(), cs_blob->GetBufferSize(), nullptr, &shader)) ||
					    !shader)
					{
						detail::log_fsr("RGBA16F converter compute shader compile/create failed");
						reset_locked();
						return nullptr;
					}
					bound_device = dev;
				}

				auto& target = eyes[eye];
				if (!target.tex || !target.uav ||
				    target.width != src_desc.Width || target.height != src_desc.Height)
				{
					target.reset();
					D3D11_TEXTURE2D_DESC dst_desc{};
					dst_desc.Width = src_desc.Width;
					dst_desc.Height = src_desc.Height;
					dst_desc.MipLevels = 1;
					dst_desc.ArraySize = 1;
					dst_desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
					dst_desc.SampleDesc.Count = 1;
					dst_desc.Usage = D3D11_USAGE_DEFAULT;
					dst_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
					if (FAILED(dev->CreateTexture2D(&dst_desc, nullptr, &target.tex)) || !target.tex)
					{
						detail::log_fsr("RGBA16F converter target allocation failed (%ux%u)",
							src_desc.Width,
							src_desc.Height);
						target.reset();
						return nullptr;
					}

					D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
					uav_desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
					uav_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
					if (FAILED(dev->CreateUnorderedAccessView(target.tex.Get(), &uav_desc, &target.uav)) ||
					    !target.uav)
					{
						detail::log_fsr("RGBA16F converter UAV creation failed");
						target.reset();
						return nullptr;
					}
					target.width = src_desc.Width;
					target.height = src_desc.Height;
				}

				D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
				srv_desc.Format = src_desc.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS
					? DXGI_FORMAT_R16G16B16A16_FLOAT
					: src_desc.Format;
				srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				srv_desc.Texture2D.MipLevels = 1;
				Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> src_srv;
				if (FAILED(dev->CreateShaderResourceView(source, &srv_desc, &src_srv)) || !src_srv)
				{
					detail::log_fsr("RGBA16F converter SRV creation failed (fmt=%u)",
						static_cast<unsigned>(srv_desc.Format));
					return nullptr;
				}

				{
					const auto queue_guard = d3d11::acquire_gpu_queue_interop();

					Microsoft::WRL::ComPtr<ID3D11ComputeShader> prev_cs;
					ID3D11ClassInstance* prev_inst[8]{};
					UINT prev_inst_count = 8;
					ctx->CSGetShader(&prev_cs, prev_inst, &prev_inst_count);

					Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> prev_srv;
					ctx->CSGetShaderResources(0, 1, &prev_srv);

					Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> prev_uav;
					ctx->CSGetUnorderedAccessViews(0, 1, &prev_uav);

					ID3D11ShaderResourceView* const srv_ptr = src_srv.Get();
					ID3D11UnorderedAccessView* const uav_ptr = target.uav.Get();
					ctx->CSSetShader(shader.Get(), nullptr, 0);
					ctx->CSSetShaderResources(0, 1, &srv_ptr);
					ctx->CSSetUnorderedAccessViews(0, 1, &uav_ptr, nullptr);

					ctx->Dispatch((src_desc.Width + 7u) / 8u, (src_desc.Height + 7u) / 8u, 1u);

					ID3D11ShaderResourceView* const null_srv = nullptr;
					ID3D11UnorderedAccessView* const null_uav = nullptr;
					ctx->CSSetShaderResources(0, 1, &null_srv);
					ctx->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);

					ID3D11ShaderResourceView* const restore_srv = prev_srv.Get();
					if (restore_srv)
						ctx->CSSetShaderResources(0, 1, &restore_srv);

					ID3D11UnorderedAccessView* const restore_uav = prev_uav.Get();
					if (restore_uav)
						ctx->CSSetUnorderedAccessViews(0, 1, &restore_uav, nullptr);

					ctx->CSSetShader(prev_cs.Get(), prev_inst, prev_inst_count);
					for (UINT i = 0; i < prev_inst_count && i < 8u; ++i)
					{
						if (prev_inst[i])
							prev_inst[i]->Release();
					}
				}

				return target.tex.Get();
			}
		};

		rgba16f_converter color_converter;

		struct dx12_eye_state
		{
			Microsoft::WRL::ComPtr<ID3D12CommandAllocator> cmd_alloc;
			Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmd_list;
			HANDLE fence_event{};
			std::uint64_t in_flight_fence_value{};

			Microsoft::WRL::ComPtr<ID3D12Resource> color_d12;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> color_d11;
			Microsoft::WRL::ComPtr<ID3D12Resource> depth_d12;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> depth_d11;
			Microsoft::WRL::ComPtr<ID3D12Resource> mv_d12;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> mv_d11;
			Microsoft::WRL::ComPtr<ID3D12Resource> exposure_d12;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> exposure_d11;
			Microsoft::WRL::ComPtr<ID3D12Resource> output_d12;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> output_d11;

			ffxContext ffx_ctx{};
			detail::eye_history_tracker hist{};

			void wait_idle(ID3D12Fence* fence) noexcept
			{
				if (fence && fence_event && in_flight_fence_value != 0 &&
				    fence->GetCompletedValue() < in_flight_fence_value)
				{
					if (SUCCEEDED(fence->SetEventOnCompletion(in_flight_fence_value, fence_event)))
						WaitForSingleObject(fence_event, 2000);
				}
				in_flight_fence_value = 0;
			}

			void reset(detail::ffx_dll_api& api, ID3D12Fence* fence) noexcept
			{
				wait_idle(fence);
				if (ffx_ctx && api.destroy_context)
					api.destroy_context(&ffx_ctx, nullptr);
				ffx_ctx = nullptr;

				output_d11.Reset();
				output_d12.Reset();
				exposure_d11.Reset();
				exposure_d12.Reset();
				mv_d11.Reset();
				mv_d12.Reset();
				depth_d11.Reset();
				depth_d12.Reset();
				color_d11.Reset();
				color_d12.Reset();

				cmd_list.Reset();
				cmd_alloc.Reset();
				if (fence_event)
				{
					CloseHandle(fence_event);
					fence_event = nullptr;
				}
				hist.reset();
			}
		};

		[[nodiscard]] bool create_shared_texture_pair(ID3D11Device* d11_device,
			ID3D12Device* d12_device,
			const std::uint32_t width,
			const std::uint32_t height,
			const DXGI_FORMAT format,
			const bool allow_uav,
			Microsoft::WRL::ComPtr<ID3D12Resource>& out_d12,
			Microsoft::WRL::ComPtr<ID3D11Texture2D>& out_d11) noexcept
		{
			out_d12.Reset();
			out_d11.Reset();

			D3D11_TEXTURE2D_DESC td{};
			td.Width = width;
			td.Height = height;
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = format;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT;
			td.BindFlags = D3D11_BIND_SHADER_RESOURCE | (allow_uav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
			td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;

			const HRESULT create_hr = d11_device->CreateTexture2D(&td, nullptr, &out_d11);
			Microsoft::WRL::ComPtr<IDXGIResource1> dxgi_res;
			const HRESULT qi_hr = (SUCCEEDED(create_hr) && out_d11) ? out_d11.As(&dxgi_res) : E_FAIL;

			HANDLE nt_handle = nullptr;
			const HRESULT handle_hr = (SUCCEEDED(qi_hr) && dxgi_res)
				? dxgi_res->CreateSharedHandle(
					  nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &nt_handle)
				: E_FAIL;

			const HRESULT open_hr = (SUCCEEDED(handle_hr) && nt_handle)
				? d12_device->OpenSharedHandle(nt_handle, IID_PPV_ARGS(&out_d12))
				: E_FAIL;
			if (nt_handle)
				CloseHandle(nt_handle);

			if (SUCCEEDED(create_hr) && SUCCEEDED(qi_hr) && SUCCEEDED(handle_hr) && SUCCEEDED(open_hr) &&
			    out_d11 && out_d12)
			{
				return true;
			}

			out_d11.Reset();
			out_d12.Reset();
			static std::atomic_uint32_t fail_logs{0};
			if (fail_logs.fetch_add(1, std::memory_order_relaxed) < 16u)
			{
				detail::log_fsr(
					"DX12 shared tex failed: %ux%u fmt=%u uav=%d create_d11=0x%08lx qi=0x%08lx handle=0x%08lx open_d12=0x%08lx",
					width,
					height,
					static_cast<unsigned>(format),
					allow_uav ? 1 : 0,
					static_cast<unsigned long>(create_hr),
					static_cast<unsigned long>(qi_hr),
					static_cast<unsigned long>(handle_hr),
					static_cast<unsigned long>(open_hr));
			}
			return false;
		}

		struct dx12_upscaler_backend
		{
			HMODULE d3d12_mod{};
			pfn_d3d12_create_device d3d12_create_device{};
			detail::ffx_dll_api api{};

			Microsoft::WRL::ComPtr<ID3D11Device> bound_d11_device;
			Microsoft::WRL::ComPtr<ID3D11Device5> d11_device5;
			Microsoft::WRL::ComPtr<ID3D11DeviceContext4> d11_context4;

			Microsoft::WRL::ComPtr<ID3D12Device> d12_device;
			Microsoft::WRL::ComPtr<ID3D12CommandQueue> d12_queue;
			Microsoft::WRL::ComPtr<ID3D12Fence> shared_fence_d12;
			Microsoft::WRL::ComPtr<ID3D11Fence> shared_fence_d11;
			std::uint64_t fence_counter{0};
			std::array<dx12_eye_state, 2> eyes{};
			std::string provider_version{"unknown"};
			std::string available_versions{"unknown"};
			std::vector<std::uint64_t> version_ids{};
			std::vector<std::string> version_names{};
			bool device_ready{};

			[[nodiscard]] bool ensure_dlls(std::atomic<const char*>& reason_out) noexcept
			{
				if (api.ready && d3d12_create_device)
					return true;
				if (api.attempted)
					return false;
				api.attempted = true;

				d3d12_mod = LoadLibraryW(L"d3d12.dll");
				if (!d3d12_mod)
				{
					reason_out.store("failed to load d3d12.dll", std::memory_order_relaxed);
					return false;
				}
				d3d12_create_device = reinterpret_cast<pfn_d3d12_create_device>(
					GetProcAddress(d3d12_mod, "D3D12CreateDevice"));
				if (!d3d12_create_device)
				{
					reason_out.store("missing D3D12CreateDevice", std::memory_order_relaxed);
					return false;
				}
				return api.load_loader(L"amd_fidelityfx_loader_dx12.dll",
					"amd_fidelityfx_loader_dx12.dll not found",
					reason_out);
			}

			void reset_device() noexcept
			{
				for (auto& eye : eyes)
					eye.reset(api, shared_fence_d12.Get());

				shared_fence_d11.Reset();
				shared_fence_d12.Reset();
				d12_queue.Reset();
				d12_device.Reset();
				d11_context4.Reset();
				d11_device5.Reset();
				bound_d11_device.Reset();
				fence_counter = 0;
				provider_version = "unknown";
				available_versions = "unknown";
				version_ids.clear();
				version_names.clear();
				device_ready = false;
			}

			void shutdown() noexcept
			{
				reset_device();
				api.unload();
				d3d12_create_device = nullptr;
				if (d3d12_mod)
				{
					FreeLibrary(d3d12_mod);
					d3d12_mod = nullptr;
				}
			}

			[[nodiscard]] bool ensure_device(ID3D11Device* d11_dev,
				ID3D11DeviceContext* d11_ctx,
				std::atomic<const char*>& reason_out) noexcept
			{
				if (bound_d11_device.Get() == d11_dev && device_ready)
					return true;

				reset_device();
				if (!d11_dev || !d11_ctx || !ensure_dlls(reason_out))
					return false;

				if (FAILED(d11_dev->QueryInterface(IID_PPV_ARGS(&d11_device5))) ||
				    FAILED(d11_ctx->QueryInterface(IID_PPV_ARGS(&d11_context4))))
				{
					reason_out.store("D3D11.4 (ID3D11Device5 / Context4) unsupported", std::memory_order_relaxed);
					return false;
				}

				Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_dev;
				Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
				if (FAILED(d11_dev->QueryInterface(IID_PPV_ARGS(&dxgi_dev))) ||
				    FAILED(dxgi_dev->GetAdapter(&adapter)))
				{
					reason_out.store("failed to resolve DXGI adapter from D3D11 device", std::memory_order_relaxed);
					return false;
				}

				if (FAILED(d3d12_create_device(
					    adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12_device))))
				{
					reason_out.store("D3D12CreateDevice failed on adapter", std::memory_order_relaxed);
					return false;
				}

				D3D12_COMMAND_QUEUE_DESC qdesc{};
				qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
				if (FAILED(d12_device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&d12_queue))))
				{
					reason_out.store("CreateCommandQueue(DIRECT) failed", std::memory_order_relaxed);
					return false;
				}

				if (FAILED(d12_device->CreateFence(
					    0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&shared_fence_d12))))
				{
					reason_out.store("CreateFence(SHARED) failed", std::memory_order_relaxed);
					return false;
				}

				HANDLE fence_handle = nullptr;
				if (FAILED(d12_device->CreateSharedHandle(
					    shared_fence_d12.Get(), nullptr, GENERIC_ALL, nullptr, &fence_handle)) ||
				    !fence_handle)
				{
					reason_out.store("CreateSharedHandle(Fence) failed", std::memory_order_relaxed);
					return false;
				}

				const HRESULT open_fence_hr = d11_device5->OpenSharedFence(
					fence_handle, IID_PPV_ARGS(&shared_fence_d11));
				CloseHandle(fence_handle);
				if (FAILED(open_fence_hr) || !shared_fence_d11)
				{
					reason_out.store("OpenSharedFence on D3D11 failed", std::memory_order_relaxed);
					return false;
				}

				bound_d11_device = d11_dev;
				detail::query_ffx_versions(
					api, d12_device.Get(), available_versions, version_ids, version_names);
				detail::log_fsr("DX12 device ready: available=[%s]", available_versions.c_str());
				device_ready = true;
				return true;
			}

			[[nodiscard]] bool ensure_eye(const std::uint32_t eye_index,
				const std::uint32_t render_w,
				const std::uint32_t render_h,
				const std::uint32_t display_w,
				const std::uint32_t display_h,
				const DXGI_FORMAT color_format,
				const bool hdr,
				const bool jitter_active,
				const bool auto_exposure,
				const bool debug_view,
				const int version_index,
				std::atomic<const char*>& reason_out) noexcept
			{
				auto& e = eyes[eye_index];
				if (e.ffx_ctx && e.cmd_alloc && e.cmd_list && e.fence_event &&
				    e.hist.render_w == render_w && e.hist.render_h == render_h &&
				    e.hist.display_w == display_w && e.hist.display_h == display_h &&
				    e.hist.color_format == color_format && e.hist.hdr == hdr &&
				    e.hist.jitter_active == jitter_active &&
				    e.hist.auto_exposure == auto_exposure &&
				    e.hist.debug_view == debug_view &&
				    e.hist.version_index == version_index)
				{
					return true;
				}

				e.reset(api, shared_fence_d12.Get());

				e.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
				if (!e.fence_event ||
				    FAILED(d12_device->CreateCommandAllocator(
					    D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&e.cmd_alloc))) ||
				    FAILED(d12_device->CreateCommandList(0,
					    D3D12_COMMAND_LIST_TYPE_DIRECT,
					    e.cmd_alloc.Get(),
					    nullptr,
					    IID_PPV_ARGS(&e.cmd_list))) ||
				    FAILED(e.cmd_list->Close()))
				{
					detail::log_fsr("DX12 eye=%u command list creation failed", eye_index);
					reason_out.store("D3D12 eye command list creation failed", std::memory_order_relaxed);
					e.reset(api, shared_fence_d12.Get());
					return false;
				}

				if (!create_shared_texture_pair(bound_d11_device.Get(),
					    d12_device.Get(),
					    render_w,
					    render_h,
					    color_format,
					    false,
					    e.color_d12,
					    e.color_d11) ||
				    !create_shared_texture_pair(bound_d11_device.Get(),
					    d12_device.Get(),
					    render_w,
					    render_h,
					    DXGI_FORMAT_R32_FLOAT,
					    false,
					    e.depth_d12,
					    e.depth_d11) ||
				    !create_shared_texture_pair(bound_d11_device.Get(),
					    d12_device.Get(),
					    render_w,
					    render_h,
					    DXGI_FORMAT_R16G16_FLOAT,
					    false,
					    e.mv_d12,
					    e.mv_d11) ||
				    (!auto_exposure && !create_shared_texture_pair(bound_d11_device.Get(),
					    d12_device.Get(),
					    1u,
					    1u,
					    DXGI_FORMAT_R32_FLOAT,
					    false,
					    e.exposure_d12,
					    e.exposure_d11)) ||
				    !create_shared_texture_pair(bound_d11_device.Get(),
					    d12_device.Get(),
					    display_w,
					    display_h,
					    color_format,
					    true,
					    e.output_d12,
					    e.output_d11))
				{
					reason_out.store("shared D3D11/D3D12 texture allocation failed", std::memory_order_relaxed);
					e.reset(api, shared_fence_d12.Get());
					return false;
				}
				if (!auto_exposure && e.exposure_d11)
				{
					const float exp_one = 1.0f;
					d11_context4->UpdateSubresource(
						e.exposure_d11.Get(), 0, nullptr, &exp_one, sizeof(float), sizeof(float));
				}

				ffxCreateContextDescUpscaleVersion version_desc{};
				version_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
				version_desc.header.pNext = nullptr;
				version_desc.version = FFX_UPSCALER_VERSION;

				ffxOverrideVersion override_desc{};
				override_desc.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
				override_desc.header.pNext = &version_desc.header;

				ffxCreateBackendDX12Desc backend_desc{};
				backend_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
				backend_desc.header.pNext = &version_desc.header;
				backend_desc.device = d12_device.Get();

				if (version_index >= 0 && static_cast<std::size_t>(version_index) < version_ids.size())
				{
					override_desc.versionId = version_ids[static_cast<std::size_t>(version_index)];
					backend_desc.header.pNext = &override_desc.header;
				}

				ffxCreateContextDescUpscale create_desc{};
				create_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
				create_desc.header.pNext = &backend_desc.header;
				create_desc.flags = detail::build_upscale_context_flags(
					hdr, jitter_active, auto_exposure, debug_view);
				create_desc.maxRenderSize = {render_w, render_h};
				create_desc.maxUpscaleSize = {display_w, display_h};
				create_desc.fpMessage = &detail::ffx_message_callback;

				const auto rc = api.create_context(&e.ffx_ctx, &create_desc.header, nullptr);
				if (rc != FFX_API_RETURN_OK || !e.ffx_ctx)
				{
					reason_out.store("ffxCreateContext(DX12 Upscale) failed", std::memory_order_relaxed);
					detail::log_fsr("ffxCreateContext(DX12) eye=%u failed rc=%u", eye_index, rc);
					e.reset(api, shared_fence_d12.Get());
					return false;
				}

				e.hist.render_w = render_w;
				e.hist.render_h = render_h;
				e.hist.display_w = display_w;
				e.hist.display_h = display_h;
				e.hist.color_format = color_format;
				e.hist.hdr = hdr;
				e.hist.jitter_active = jitter_active;
				e.hist.auto_exposure = auto_exposure;
				e.hist.debug_view = debug_view;
				e.hist.version_index = version_index;
				detail::query_ffx_provider(api, e.ffx_ctx, provider_version);
				detail::log_fsr("DX12 context created: eye=%u provider=%s %ux%u->%ux%u",
					eye_index,
					provider_version.c_str(),
					render_w,
					render_h,
					display_w,
					display_h);
				return true;
			}
		};

		std::mutex dx12_mutex;
		dx12_upscaler_backend dx12_backend;
		detail::shared_stats stats;

		game::dvar_t* fsr3_enabled_dvar{};
		game::dvar_t* fsr3_sharpness_dvar{};
		game::dvar_t* fsr3_version_dvar{};
		game::dvar_t* fsr3_jitter_dvar{};
		game::dvar_t* fsr3_auto_exposure_dvar{};
		game::dvar_t* fsr3_hdr_dvar{};
		game::dvar_t* fsr3_debug_dvar{};
		game::dvar_t* fsr3_shading_change_scale_dvar{};
		game::dvar_t* fsr3_accum_per_frame_dvar{};
		std::atomic_bool alive{false};

		[[nodiscard]] bool upscale_eye_dx12(const std::uint32_t eye,
			const d3d11::device_snapshot& graphics,
			ID3D11Texture2D* source,
			const D3D11_TEXTURE2D_DESC& src_desc,
			const std::uint32_t display_width,
			const std::uint32_t display_height,
			const DXGI_FORMAT uav_fmt,
			const bool hdr,
			const bool auto_exposure,
			const bool debug_view,
			const float sharpness,
			const float shading_change_scale,
			const float accum_per_frame,
			const int version_index,
			const eye_motion_vectors::eye_inputs& mv_in,
			ID3D11Texture2D*& out_upscaled) noexcept
		{
			const std::lock_guard lock(dx12_mutex);
			if (!dx12_backend.ensure_device(graphics.device.Get(), graphics.context.Get(), stats.last_reason) ||
			    !dx12_backend.ensure_eye(eye,
				    src_desc.Width,
				    src_desc.Height,
				    display_width,
				    display_height,
				    uav_fmt,
				    hdr,
				    mv_in.jitter_active,
				    auto_exposure,
				    debug_view,
				    version_index,
				    stats.last_reason))
			{
				stats.failures.fetch_add(1, std::memory_order_relaxed);
				return false;
			}

			auto& e = dx12_backend.eyes[eye];
			e.wait_idle(dx12_backend.shared_fence_d12.Get());

			auto* ctx = graphics.context.Get();
			ctx->CopyResource(e.color_d11.Get(), source);
			ctx->CopyResource(e.depth_d11.Get(), mv_in.depth_r32);
			ctx->CopyResource(e.mv_d11.Get(), mv_in.motion_vectors);

			const std::uint64_t d11_signal_val = ++dx12_backend.fence_counter;
			if (FAILED(dx12_backend.d11_context4->Signal(dx12_backend.shared_fence_d11.Get(), d11_signal_val)) ||
			    FAILED(dx12_backend.d12_queue->Wait(dx12_backend.shared_fence_d12.Get(), d11_signal_val)))
			{
				stats.failures.fetch_add(1, std::memory_order_relaxed);
				stats.last_reason.store("D3D11->D3D12 fence sync failed", std::memory_order_relaxed);
				return false;
			}

			if (FAILED(e.cmd_alloc->Reset()) ||
			    FAILED(e.cmd_list->Reset(e.cmd_alloc.Get(), nullptr)))
			{
				stats.failures.fetch_add(1, std::memory_order_relaxed);
				stats.last_reason.store("D3D12 command list reset failed", std::memory_order_relaxed);
				return false;
			}

			const auto now = std::chrono::steady_clock::now();
			if (!dx12_backend.provider_version.empty() && dx12_backend.provider_version[0] == '3' &&
			    (e.hist.shading_change_scale != shading_change_scale ||
			     e.hist.accum_per_frame != accum_per_frame))
			{
				detail::apply_fsr3_antighosting_tuning(dx12_backend.api,
					e.ffx_ctx,
					shading_change_scale,
					accum_per_frame,
					0.5f,
					e.hist.shading_change_scale < 0.0f);
				e.hist.shading_change_scale = shading_change_scale;
				e.hist.accum_per_frame = accum_per_frame;
			}
			bool reset_history = false;
			ffxDispatchDescUpscale dispatch_desc{};
			detail::populate_common_dispatch(dispatch_desc,
				src_desc.Width,
				src_desc.Height,
				display_width,
				display_height,
				hdr,
				debug_view,
				sharpness,
				mv_in,
				e.hist,
				now,
				reset_history);
			dispatch_desc.commandList = e.cmd_list.Get();
			dispatch_desc.color = ffxApiGetResourceDX12(e.color_d12.Get(), FFX_API_RESOURCE_STATE_COMMON);
			dispatch_desc.depth = ffxApiGetResourceDX12(e.depth_d12.Get(), FFX_API_RESOURCE_STATE_COMMON);
			dispatch_desc.motionVectors = ffxApiGetResourceDX12(e.mv_d12.Get(), FFX_API_RESOURCE_STATE_COMMON);
			if (!auto_exposure)
			{
				dispatch_desc.exposure = ffxApiGetResourceDX12(
					e.exposure_d12.Get(), FFX_API_RESOURCE_STATE_COMMON);
			}
			dispatch_desc.output = ffxApiGetResourceDX12(
				e.output_d12.Get(), FFX_API_RESOURCE_STATE_COMMON, FFX_API_RESOURCE_USAGE_UAV);

			const auto rc = dx12_backend.api.dispatch(&e.ffx_ctx, &dispatch_desc.header);
			const HRESULT close_hr = e.cmd_list->Close();
			if (rc != FFX_API_RETURN_OK || FAILED(close_hr))
			{
				stats.failures.fetch_add(1, std::memory_order_relaxed);
				stats.last_reason.store("ffxDispatch(DX12 Upscale) failed", std::memory_order_relaxed);
				return false;
			}

			ID3D12CommandList* lists[]{e.cmd_list.Get()};
			dx12_backend.d12_queue->ExecuteCommandLists(1, lists);

			const std::uint64_t d12_signal_val = ++dx12_backend.fence_counter;
			if (FAILED(dx12_backend.d12_queue->Signal(dx12_backend.shared_fence_d12.Get(), d12_signal_val)))
			{
				stats.failures.fetch_add(1, std::memory_order_relaxed);
				stats.last_reason.store("D3D12 fence Signal failed", std::memory_order_relaxed);
				return false;
			}
			e.in_flight_fence_value = d12_signal_val;

			if (FAILED(dx12_backend.d11_context4->Wait(dx12_backend.shared_fence_d11.Get(), d12_signal_val)))
			{
				stats.failures.fetch_add(1, std::memory_order_relaxed);
				stats.last_reason.store("D3D11 Wait on D3D12 fence failed", std::memory_order_relaxed);
				return false;
			}

			if (!e.hist.logged_first_dispatch)
			{
				e.hist.logged_first_dispatch = true;
				detail::log_fsr(
					"DX12 dispatch OK: eye=%u provider=%s %ux%u->%ux%u fmt=%u hdr=%d autoExp=%d fov=%.3f near=%.4f dFlags=0x%x",
					eye,
					dx12_backend.provider_version.c_str(),
					src_desc.Width,
					src_desc.Height,
					display_width,
					display_height,
					static_cast<unsigned>(src_desc.Format),
					hdr ? 1 : 0,
					auto_exposure ? 1 : 0,
					mv_in.fov_vertical_rad,
					mv_in.near_plane_meters,
					dispatch_desc.flags);
			}

			e.hist.last_pair_id = mv_in.pair_id;
			e.hist.last_time = now;
			e.hist.has_last_pair = true;

			stats.active_backend.store("dx12-interop", std::memory_order_relaxed);
			stats.dispatches.fetch_add(1, std::memory_order_relaxed);
			stats.last_render_w.store(src_desc.Width, std::memory_order_relaxed);
			stats.last_render_h.store(src_desc.Height, std::memory_order_relaxed);
			stats.last_display_w.store(display_width, std::memory_order_relaxed);
			stats.last_display_h.store(display_height, std::memory_order_relaxed);
			stats.last_reason.store(reset_history ? "ok (history reset)" : "ok", std::memory_order_relaxed);

			out_upscaled = e.output_d11.Get();
			return true;
		}
	}

	bool upscale_eye(const std::uint32_t eye,
		const d3d11::device_snapshot& graphics,
		ID3D11Texture2D* source,
		const std::uint32_t display_width,
		const std::uint32_t display_height,
		ID3D11Texture2D*& out_upscaled,
		const bool force_enable) noexcept
	{
		out_upscaled = nullptr;

		const bool enabled = alive.load(std::memory_order_acquire) &&
			(force_enable || (fsr3_enabled_dvar && fsr3_enabled_dvar->current.enabled));
		eye_motion_vectors::set_required_by_upscaler(enabled);
		if (!enabled)
		{
			render_tuning::fsr3_jitter_active.store(false, std::memory_order_release);
			stats.last_reason.store("disabled (vr_fsr3 = 0)", std::memory_order_relaxed);
			return false;
		}

		auto log_reject = [&](const char* reason_str,
			const std::uint32_t w,
			const std::uint32_t h,
			const DXGI_FORMAT fmt,
			const UINT samples,
			const bool mv_valid,
			const std::uint32_t mv_w,
			const std::uint32_t mv_h) noexcept
		{
			static std::atomic<const char*> last_logged_reject{nullptr};
			if (!reason_str)
			{
				last_logged_reject.store(nullptr, std::memory_order_relaxed);
				return;
			}
			if (last_logged_reject.exchange(reason_str, std::memory_order_relaxed) != reason_str)
			{
				detail::log_fsr("upscale_eye rejected: reason=%s eye=%u src=%ux%u fmt=%u samples=%u mvValid=%d mvRes=%ux%u",
					reason_str,
					eye,
					w,
					h,
					static_cast<unsigned>(fmt),
					samples,
					mv_valid ? 1 : 0,
					mv_w,
					mv_h);
			}
		};

		if (eye > 1 || !graphics.device || !graphics.context || !source ||
		    !display_width || !display_height || display_width > 16384u || display_height > 16384u)
		{
			stats.failures.fetch_add(1, std::memory_order_relaxed);
			constexpr auto* r = "invalid upscale arguments";
			stats.last_reason.store(r, std::memory_order_relaxed);
			log_reject(r, 0, 0, DXGI_FORMAT_UNKNOWN, 0, false, 0, 0);
			return false;
		}

		D3D11_TEXTURE2D_DESC src_desc{};
		source->GetDesc(&src_desc);
		if (!src_desc.Width || !src_desc.Height || src_desc.SampleDesc.Count != 1)
		{
			stats.failures.fetch_add(1, std::memory_order_relaxed);
			constexpr auto* r = "unsupported MSAA/empty source texture";
			stats.last_reason.store(r, std::memory_order_relaxed);
			log_reject(r, src_desc.Width, src_desc.Height, src_desc.Format, src_desc.SampleDesc.Count, false, 0, 0);
			return false;
		}

		bool hdr = false;
		const DXGI_FORMAT uav_fmt = map_uav_safe_color_format(src_desc.Format, hdr);
		if (uav_fmt == DXGI_FORMAT_UNKNOWN)
		{
			stats.failures.fetch_add(1, std::memory_order_relaxed);
			constexpr auto* r = "unsupported source color DXGI format";
			stats.last_reason.store(r, std::memory_order_relaxed);
			log_reject(r, src_desc.Width, src_desc.Height, src_desc.Format, src_desc.SampleDesc.Count, false, 0, 0);
			return false;
		}

		eye_motion_vectors::eye_inputs mv_in{};
		if (!eye_motion_vectors::get_eye_inputs(eye, mv_in) || !mv_in.valid ||
		    !mv_in.motion_vectors || !mv_in.depth_r32)
		{
			constexpr auto* r = "waiting for motion vectors + depth inputs";
			stats.last_reason.store(r, std::memory_order_relaxed);
			log_reject(r, src_desc.Width, src_desc.Height, src_desc.Format, src_desc.SampleDesc.Count,
				mv_in.valid, mv_in.width, mv_in.height);
			return false;
		}

		if (mv_in.width != src_desc.Width || mv_in.height != src_desc.Height)
		{
			constexpr auto* r = "source/MV resolution mismatch";
			stats.last_reason.store(r, std::memory_order_relaxed);
			log_reject(r, src_desc.Width, src_desc.Height, src_desc.Format, src_desc.SampleDesc.Count,
				mv_in.valid, mv_in.width, mv_in.height);
			return false;
		}

		const float sharpness = fsr3_sharpness_dvar
			? std::clamp(fsr3_sharpness_dvar->current.value, 0.0f, 1.0f)
			: 0.35f;
		const int version_index = fsr3_version_dvar ? fsr3_version_dvar->current.integer : -1;
		const bool want_jitter = fsr3_jitter_dvar && fsr3_jitter_dvar->current.enabled;
		const bool auto_exposure = !fsr3_auto_exposure_dvar || fsr3_auto_exposure_dvar->current.enabled;
		const int hdr_mode = fsr3_hdr_dvar ? fsr3_hdr_dvar->current.integer : -1;
		if (hdr_mode == 0)
			hdr = false;
		else if (hdr_mode == 1)
			hdr = true;
		const bool debug_view = fsr3_debug_dvar && fsr3_debug_dvar->current.enabled;
		const float shading_change_scale = fsr3_shading_change_scale_dvar
			? std::clamp(fsr3_shading_change_scale_dvar->current.value, 0.5f, 10.0f)
			: 2.5f;
		const float accum_per_frame = fsr3_accum_per_frame_dvar
			? std::clamp(fsr3_accum_per_frame_dvar->current.value, 0.05f, 1.0f)
			: 0.20f;

		if (src_desc.Format == DXGI_FORMAT_R11G11B10_FLOAT ||
		    (src_desc.Format != uav_fmt && uav_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT))
		{
			ID3D11Texture2D* const converted = color_converter.convert(eye, graphics, source, src_desc);
			if (!converted)
			{
				stats.failures.fetch_add(1, std::memory_order_relaxed);
				constexpr auto* r = "R11G11B10F -> RGBA16F conversion failed";
				stats.last_reason.store(r, std::memory_order_relaxed);
				log_reject(r, src_desc.Width, src_desc.Height, src_desc.Format, src_desc.SampleDesc.Count,
					mv_in.valid, mv_in.width, mv_in.height);
				return false;
			}
			source = converted;
			src_desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		}
		log_reject(nullptr, 0, 0, DXGI_FORMAT_UNKNOWN, 0, false, 0, 0);

		render_tuning::fsr3_render_width.store(src_desc.Width, std::memory_order_release);
		render_tuning::fsr3_render_height.store(src_desc.Height, std::memory_order_release);
		render_tuning::fsr3_display_width.store(display_width, std::memory_order_release);
		render_tuning::fsr3_jitter_active.store(want_jitter, std::memory_order_release);

		bool is_dxvk = false;
		const bool vk_ok = detail::try_upscale_eye_vk(eye,
			graphics,
			source,
			src_desc,
			display_width,
			display_height,
			uav_fmt,
			hdr,
			auto_exposure,
			debug_view,
			sharpness,
			shading_change_scale,
			accum_per_frame,
			version_index,
			mv_in,
			stats,
			out_upscaled,
			is_dxvk);
		if (is_dxvk)
			return vk_ok;

		return upscale_eye_dx12(eye,
			graphics,
			source,
			src_desc,
			display_width,
			display_height,
			uav_fmt,
			hdr,
			auto_exposure,
			debug_view,
			sharpness,
			shading_change_scale,
			accum_per_frame,
			version_index,
			mv_in,
			out_upscaled);
	}

	class component final : public component_interface
	{
	  public:
		void post_unpack() override
		{
			fsr3_enabled_dvar = dvars::register_bool("vr_fsr3",
				false,
				game::DVAR_FLAG_SAVED,
				"Enable per-eye AMD FSR 3.1 / FSR 4 upscaling (native Vulkan on DXVK or DX12 interop)");
			fsr3_sharpness_dvar = dvars::register_float("vr_fsr3Sharpness",
				0.35f,
				0.0f,
				1.0f,
				game::DVAR_FLAG_SAVED,
				"Sharpness for AMD FSR 3.1 / FSR 4 upscaler");
			fsr3_version_dvar = dvars::register_int("vr_fsr3Version",
				-1,
				-1,
				15,
				game::DVAR_FLAG_SAVED,
				"Override FidelityFX upscaler provider index (-1 = auto)");
			fsr3_jitter_dvar = dvars::register_bool("vr_fsr3Jitter",
				true,
				game::DVAR_FLAG_SAVED,
				"Enable Halton 2,3 sub-pixel projection jitter per eye for FSR temporal upscaling");
			fsr3_auto_exposure_dvar = dvars::register_bool("vr_fsr3AutoExposure",
				true,
				game::DVAR_FLAG_SAVED,
				"Let AMD FSR evaluate scene auto-exposure instead of fixed 1.0 exposure");
			fsr3_hdr_dvar = dvars::register_int("vr_fsr3Hdr",
				-1,
				-1,
				1,
				game::DVAR_FLAG_SAVED,
				"Override FSR HDR input flag (-1 = auto from format, 0 = force SDR, 1 = force HDR)");
			fsr3_debug_dvar = dvars::register_bool("vr_fsr3Debug",
				false,
				game::DVAR_FLAG_NONE,
				"Enable FidelityFX FSR debug overlay visualization");
			fsr3_shading_change_scale_dvar = dvars::register_float("vr_fsr3ShadingChangeScale",
				2.5f,
				0.5f,
				10.0f,
				game::DVAR_FLAG_SAVED,
				"FSR 3.1 anti-ghosting reactiveness multiplier for shading changes");
			fsr3_accum_per_frame_dvar = dvars::register_float("vr_fsr3AccumPerFrame",
				0.20f,
				0.05f,
				1.0f,
				game::DVAR_FLAG_SAVED,
				"FSR 3.1 history accumulation added per frame on disocclusion (lower = less ghosting)");

			try
			{
				std::string profile = launcher_vr_settings::read_profile();
				const char* source_label = "read_profile";
				if (profile.empty())
				{
					wchar_t exe_path[MAX_PATH]{};
					if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0)
					{
						const auto fallback = std::filesystem::path(exe_path).parent_path() / L"overlord-mwr" / L"profile" / L"players2" / L"config.cfg";
						if (std::ifstream in(fallback, std::ios::binary); in.is_open())
						{
							profile.assign((std::istreambuf_iterator<char>(in)), {});
							source_label = "fallback_config";
						}
					}
				}
				const auto raw_en = launcher_vr_settings::read_raw_setting(profile, "vr_fsr3");
				const auto raw_ver = launcher_vr_settings::read_raw_setting(profile, "vr_fsr3Version");
				if (raw_en)
				{
					const bool seeded = (*raw_en == "1" || *raw_en == "true" || *raw_en == "on");
					if (fsr3_enabled_dvar)
						fsr3_enabled_dvar->current.enabled = fsr3_enabled_dvar->latched.enabled = seeded;
				}
				if (raw_ver)
				{
					int ver = -1;
					const auto parsed = std::from_chars(raw_ver->data(), raw_ver->data() + raw_ver->size(), ver);
					if (parsed.ec == std::errc{} && parsed.ptr == raw_ver->data() + raw_ver->size() &&
					    ver >= -1 && ver <= 15 && fsr3_version_dvar)
					{
						fsr3_version_dvar->current.integer = fsr3_version_dvar->latched.integer = ver;
					}
				}
				char backend_env[64]{};
				const bool has_backend = GetEnvironmentVariableA("H2V_VR_BACKEND", backend_env, sizeof(backend_env)) > 0;
				detail::log_fsr("MWR startup FSR3 seed (%s, %zuB): vr_fsr3=%s vr_fsr3Version=%s (effective en=%d ver=%d dxvk=%d backend=%s)",
					source_label,
					profile.size(),
					raw_en ? raw_en->c_str() : "<missing>",
					raw_ver ? raw_ver->c_str() : "<missing>",
					(fsr3_enabled_dvar && fsr3_enabled_dvar->current.enabled) ? 1 : 0,
					fsr3_version_dvar ? fsr3_version_dvar->current.integer : -1,
					dxvk_runtime::active() ? 1 : 0,
					has_backend ? backend_env : "openxr(default)");
			}
			catch (const std::exception& e)
			{
				detail::log_fsr("MWR startup FSR3 seed exception: %s", e.what());
			}
			catch (...)
			{
				detail::log_fsr("MWR startup FSR3 seed unknown exception");
			}

			alive.store(true, std::memory_order_release);

			command::add("vr_fsr3_status", []
			{
				const bool en = fsr3_enabled_dvar && fsr3_enabled_dvar->current.enabled;
				const float sharp = fsr3_sharpness_dvar ? fsr3_sharpness_dvar->current.value : 0.0f;
				const bool auto_exp = !fsr3_auto_exposure_dvar || fsr3_auto_exposure_dvar->current.enabled;
				const int hdr_mode = fsr3_hdr_dvar ? fsr3_hdr_dvar->current.integer : -1;
				const bool debug_view = fsr3_debug_dvar && fsr3_debug_dvar->current.enabled;
				const float shading_change_scale = fsr3_shading_change_scale_dvar
					? std::clamp(fsr3_shading_change_scale_dvar->current.value, 0.5f, 10.0f)
					: 2.5f;
				const float accum_per_frame = fsr3_accum_per_frame_dvar
					? std::clamp(fsr3_accum_per_frame_dvar->current.value, 0.05f, 1.0f)
					: 0.20f;

				detail::vk_backend_status vk_st{};
				detail::get_vk_status(vk_st);

				std::string provider = vk_st.provider;
				std::string available = vk_st.available;
				bool dll_ready = vk_st.dll_ready;
				bool dev_ready = vk_st.dev_ready;
				if (!dev_ready)
				{
					const std::lock_guard lock(dx12_mutex);
					if (dx12_backend.device_ready || !vk_st.dll_ready)
					{
						dll_ready = dx12_backend.api.ready;
						dev_ready = dx12_backend.device_ready;
						provider = dx12_backend.provider_version;
						available = dx12_backend.available_versions;
					}
				}

				console::info(
					"[VR FSR3/4] enabled=%d backend=%s sharp=%.2f shade=%.2f accum=%.2f autoExp=%d hdrMode=%d debug=%d "
					"dll=%d dev=%d dispatches=%llu failures=%llu "
					"render=%ux%u display=%ux%u active_provider=%s available=[%s] reason=%s\n",
					en ? 1 : 0,
					stats.active_backend.load(std::memory_order_relaxed),
					sharp,
					shading_change_scale,
					accum_per_frame,
					auto_exp ? 1 : 0,
					hdr_mode,
					debug_view ? 1 : 0,
					dll_ready ? 1 : 0,
					dev_ready ? 1 : 0,
					stats.dispatches.load(std::memory_order_relaxed),
					stats.failures.load(std::memory_order_relaxed),
					stats.last_render_w.load(std::memory_order_relaxed),
					stats.last_render_h.load(std::memory_order_relaxed),
					stats.last_display_w.load(std::memory_order_relaxed),
					stats.last_display_h.load(std::memory_order_relaxed),
					provider.c_str(),
					available.c_str(),
					stats.last_reason.load(std::memory_order_relaxed));
			});
		}

		void pre_destroy() override
		{
			alive.store(false, std::memory_order_release);
			render_tuning::fsr3_jitter_active.store(false, std::memory_order_release);
			eye_motion_vectors::set_required_by_upscaler(false);
			color_converter.reset();
			detail::shutdown_vk();
			const std::lock_guard lock(dx12_mutex);
			dx12_backend.shutdown();
		}
	};
}

REGISTER_COMPONENT(vr::eye_fsr3_upscaler::component)
