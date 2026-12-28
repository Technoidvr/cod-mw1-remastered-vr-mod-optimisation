#pragma once
#include <d3d11.h>
#include <dxgi.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <string>

// MWR: optional Vulkan renderer (vr_dxvk). DXVK is loaded by full path from
// overlord-mwr/dxvk and handed only to the game's own CreateDXGIFactory /
// D3D11CreateDevice imports (component/d3d11.cpp). The process-wide names
// d3d11.dll/dxgi.dll stay the system ones, so in-process OpenXR runtimes that
// create their own D3D11 device for Vulkan interop (Virtual Desktop's VDXR:
// shared ID3D11Fence -> VkSemaphore) get real D3D11. With DXVK as the game
// folder's d3d11.dll that fence failed and xrCreateSession returned
// XR_ERROR_RUNTIME_FAILURE.
namespace dxvk_runtime
{
	struct entry_points
	{
		decltype(&CreateDXGIFactory1) create_factory1{};
		decltype(&D3D11CreateDevice) create_device{};
	};

	namespace detail
	{
		inline entry_points& state()
		{
			static entry_points value{};
			return value;
		}

		inline std::filesystem::path bundle_directory()
		{
			std::wstring path(MAX_PATH, L'\0');
			for (;;)
			{
				const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
				if (length == 0) throw std::runtime_error("Could not locate overlord.exe for the Vulkan renderer (DXVK).");
				if (length < path.size()) { path.resize(length); break; }
				path.resize(path.size() * 2);
			}
			return std::filesystem::path(path).parent_path() / L"overlord-mwr" / L"dxvk";
		}

		inline std::filesystem::path boot_sentinel_path()
		{
			return bundle_directory().parent_path() / L"dxvk_boot.pending";
		}

		inline std::filesystem::path watchdog_log_path()
		{
			std::wstring path(MAX_PATH, L'\0');
			for (;;)
			{
				const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
				if (length == 0) return L"overlord_dxvk_watchdog.log";
				if (length < path.size()) { path.resize(length); break; }
				path.resize(path.size() * 2);
			}
			return std::filesystem::path(path).parent_path() / L"overlord_dxvk_watchdog.log";
		}

		inline void write_watchdog_note(const char* message) noexcept
		{
			try
			{
				std::ofstream out(watchdog_log_path(), std::ios::app);
				if (out.is_open())
					out << "[" << GetTickCount64() << "] " << message << "\n";
			}
			catch (...)
			{
			}
		}

		// DXVK d3d11 imports CreateDXGIFactory1 by the name dxgi.dll, which the
		// loader binds to the already loaded system dxgi. Point that one slot at
		// DXVK's dxgi (an adapter-less D3D11CreateDevice needs a DXVK factory).
		inline bool bind_factory_import(HMODULE module, void* target)
		{
			const auto base = reinterpret_cast<std::uint8_t*>(module);
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
			const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
			if (!directory.VirtualAddress) return false;
			for (auto* entry = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress); entry->Name; ++entry)
			{
				if (_stricmp(reinterpret_cast<const char*>(base + entry->Name), "dxgi.dll") != 0) continue;
				auto* names = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + (entry->OriginalFirstThunk ? entry->OriginalFirstThunk : entry->FirstThunk));
				auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + entry->FirstThunk);
				for (; names->u1.AddressOfData; ++names, ++slots)
				{
					if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
					const auto* name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
					if (std::strcmp(reinterpret_cast<const char*>(name->Name), "CreateDXGIFactory1") != 0) continue;
					DWORD protect{};
					if (!VirtualProtect(&slots->u1.Function, sizeof(slots->u1.Function), PAGE_READWRITE, &protect)) return false;
					slots->u1.Function = reinterpret_cast<ULONG_PTR>(target);
					VirtualProtect(&slots->u1.Function, sizeof(slots->u1.Function), protect, &protect);
					return true;
				}
			}
			return false;
		}

		inline HMODULE load_side_by_side(const std::filesystem::path& file)
		{
			if (!std::filesystem::is_regular_file(file))
				throw std::runtime_error("The Vulkan renderer (DXVK) files are missing from overlord-mwr\\dxvk. "
					"Reinstall MWR VR or turn the Vulkan renderer off.");
			const auto module = LoadLibraryExW(file.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			if (!module)
				throw std::runtime_error("Could not load the Vulkan renderer (DXVK) error " + std::to_string(GetLastError()) +
					". Turn the Vulkan renderer off in the launcher.");
			// A full-path load must map a second module, never return the system one.
			wchar_t loaded[MAX_PATH]{};
			std::error_code error;
			if (!GetModuleFileNameW(module, loaded, MAX_PATH) ||
				!std::filesystem::equivalent(std::filesystem::path(loaded), file, error))
				throw std::runtime_error("The Vulkan renderer (DXVK) could not load beside the system DirectX DLLs.");
			return module;
		}
	}

	// Called once at startup, before the game binary's imports are resolved.
	// OVERLORD_MWR_DXVK=0/1 overrides the saved setting (mock tests).
	inline void select(bool enabled)
	{
		bool env_forced = false;
		if (wchar_t value[8]{}; GetEnvironmentVariableW(L"OVERLORD_MWR_DXVK", value, 8) == 1 &&
			(value[0] == L'0' || value[0] == L'1'))
		{
			enabled = value[0] == L'1';
			env_forced = true;
		}
		if (!enabled || detail::state().create_device) return;
		const auto sentinel = detail::boot_sentinel_path();
		if (!env_forced)
		{
			std::error_code ec;
			if (std::filesystem::exists(sentinel, ec) && !ec)
			{
				std::filesystem::remove(sentinel, ec);
				detail::write_watchdog_note("Previous DXVK launch did not reach first VR frame; auto-falling back to native D3D11.");
				return;
			}
			std::filesystem::create_directories(sentinel.parent_path(), ec);
			std::ofstream marker(sentinel, std::ios::trunc);
			if (marker.is_open())
				marker << GetTickCount64() << "\n";
		}
		// OpenXR's xrWaitFrame paces VR frames. DXVK must not add its own pacing
		// on the desktop mirror swap chain: no latency sleep (NV low latency),
		// no frame-rate limiter and no forced v-sync. Options the user already set
		// in DXVK_CONFIG come later and win.
		const auto directory = detail::bundle_directory();
		{
			const auto cache_dir = directory.parent_path() / L"cache";
			std::error_code ec;
			std::filesystem::create_directories(cache_dir, ec);
			wchar_t existing_env[16]{};
			if (GetEnvironmentVariableW(L"DXVK_STATE_CACHE", existing_env, 16) == 0)
				SetEnvironmentVariableW(L"DXVK_STATE_CACHE", L"1");
			wchar_t existing_path[MAX_PATH]{};
			if (GetEnvironmentVariableW(L"DXVK_STATE_CACHE_PATH", existing_path, MAX_PATH) == 0 && !cache_dir.empty())
				SetEnvironmentVariableW(L"DXVK_STATE_CACHE_PATH", cache_dir.c_str());

			std::wstring config = L"dxvk.enableGraphicsPipelineLibrary = True; dxvk.numCompilerThreads = 4; d3d11.cachedDynamicResources = vi; d3d11.relaxedBarriers = True; d3d11.relaxedGraphicsBarriers = True; dxvk.latencySleep = False; dxgi.maxFrameRate = 0; dxgi.syncInterval = 0";
			wchar_t existing[1024]{};
			if (const auto length = GetEnvironmentVariableW(L"DXVK_CONFIG", existing, 1024); length > 0 && length < 1024)
				config += L"; " + std::wstring(existing, length);
			SetEnvironmentVariableW(L"DXVK_CONFIG", config.c_str());
		}
		const auto dxgi = detail::load_side_by_side(directory / L"dxgi.dll");
		const auto d3d11 = detail::load_side_by_side(directory / L"d3d11.dll");
		entry_points points{};
		points.create_factory1 = reinterpret_cast<decltype(points.create_factory1)>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
		points.create_device = reinterpret_cast<decltype(points.create_device)>(GetProcAddress(d3d11, "D3D11CreateDevice"));
		if (!points.create_factory1 || !points.create_device ||
			!detail::bind_factory_import(d3d11, reinterpret_cast<void*>(points.create_factory1)))
			throw std::runtime_error("The bundled Vulkan renderer (DXVK) is incomplete. Reinstall MWR VR or turn it off.");
		detail::state() = points;
	}

	// Called once after the first VR frame is submitted cleanly.
	inline void mark_boot_healthy() noexcept
	{
		static std::once_flag once;
		std::call_once(once, []() noexcept
		{
			try
			{
				std::error_code ec;
				std::filesystem::remove(detail::boot_sentinel_path(), ec);
			}
			catch (...)
			{
			}
		});
	}

	// Null when the game uses the system Direct3D 11.
	inline const entry_points* active()
	{
		return detail::state().create_device ? &detail::state() : nullptr;
	}
}
