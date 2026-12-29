#pragma once
#include "../controller_input.hpp"
#include "../head_pose_bridge.hpp"
#include "../hud_controller.hpp"
#include "../handedness.hpp"
#include "../eye_composition.hpp"
#include "../hud_prompts.hpp"
#include "../engine_stereo_view.hpp"
#include "../native_conversion_command_list.hpp"
#include "native_ammunition.hpp"
#include "underbarrel_runtime.hpp"
#include "weapon_fire_selector.hpp"
#include "world_interaction.hpp"
#include "component/command.hpp"
#include "component/console.hpp"
#include "component/game_text.hpp"
#include "component/scheduler.hpp"
#include "game/dvars.hpp"
#include "game/game.hpp"
#include <utils/image.hpp>
#include <utils/io.hpp>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#pragma comment(lib, "d3dcompiler.lib")

namespace vr::gameplay::visual_tutorial
{
	inline constexpr unsigned panel_w = 640, panel_h = 384;
	inline constexpr unsigned hint_w = 512, hint_h = 200;
	inline constexpr int total_steps = 9;
	inline constexpr const char* training_map_name = "killhouse";

	enum class hint_kind : int { none = 0, reload = 1, holster = 2, air_support = 3, grenade_launcher = 4, grenade_launcher_reload = 5, pickup_left = 6, pickup_right = 7, pickup_both = 8, fire_mode = 9, action_prompt = 10 };

	namespace detail
	{
		inline game::dvar_t* enabled_dvar{};
		inline game::dvar_t* done_dvar{};
		inline game::dvar_t* hints_dvar{};
		inline game::dvar_t* controller_dvar{};
		inline std::atomic_bool alive{false};
		inline std::atomic_bool active{false};
		inline std::atomic_bool completed_banner{false};
		inline std::atomic_bool session_dismissed{false};
		inline std::atomic<int> step_idx{0};
		inline std::atomic_bool step_validated{false};
		inline std::uint64_t step_validated_ms{};
		inline std::uint64_t banner_end_ms{};
		inline std::uint64_t skip_hold_start_ms{};
		inline std::string last_map{};
		inline bool first_launch_checked{};
		inline std::uint64_t map_entered_ms{};
		inline std::uint64_t empty_hands_since_ms{};
		inline std::uint64_t active_hint_until_ms{};
		inline bool holster_hint_shown{};
		inline bool air_hint_shown{};
		inline bool gl_hint_shown{};
		inline std::atomic<hint_kind> current_hint{hint_kind::none};
		inline std::atomic_bool in_gameplay{false};
		inline eye_composition::consumer_registration registration{};

		// Smooth world-anchored walkthrough board pose
		struct board_pose
		{
			bool valid{};
			std::array<float, 3> center{};
			float yaw_rad{};
			std::uint64_t reference_generation{};
		};
		inline std::mutex board_mutex;
		inline board_pose board{};

		inline constexpr char quad_shader[] = R"(
cbuffer QuadCB : register(b0) {
    float4 corners[4];
    float4 tint;
};
Texture2D<float4> tex : register(t0);
SamplerState linear_clamp : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut vs(uint id : SV_VertexID) {
    VSOut o;
    o.pos = corners[id];
    o.uv = float2((id & 1) ? 1.0 : 0.0, (id & 2) ? 1.0 : 0.0);
    return o;
}

float3 to_linear(float3 x) {
    float3 high = pow(max((x + 0.055) / 1.055, 0.0), 2.4);
    return float3(
        x.r <= 0.04045 ? x.r / 12.92 : high.r,
        x.g <= 0.04045 ? x.g / 12.92 : high.g,
        x.b <= 0.04045 ? x.b / 12.92 : high.b);
}

float4 ps(VSOut v) : SV_Target {
    float4 s = tex.Sample(linear_clamp, v.uv) * tint;
    if (s.a <= 0.01) discard;
    return float4(to_linear(saturate(s.rgb)), saturate(s.a));
}
)";

		struct gpu_state
		{
			Microsoft::WRL::ComPtr<ID3D11Device> device;
			Microsoft::WRL::ComPtr<ID3D11DeviceContext> deferred;
			Microsoft::WRL::ComPtr<ID3D11VertexShader> vs;
			Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;
			Microsoft::WRL::ComPtr<ID3D11Buffer> cb;
			Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler;
			Microsoft::WRL::ComPtr<ID3D11RasterizerState> raster;
			Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depth_off;
			Microsoft::WRL::ComPtr<ID3D11BlendState> blend;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> panel_tex;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> panel_srv;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> hint_tex;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> hint_srv;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> pickup_tex;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> pickup_srv;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> mode_tex;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> mode_srv;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> action_tex;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> action_srv;
			std::vector<std::uint32_t> panel_px;
			std::vector<std::uint32_t> hint_px;
			std::vector<std::uint32_t> pickup_px;
			std::vector<std::uint32_t> mode_px;
			std::vector<std::uint32_t> action_px;
			std::uint64_t last_panel_ms{};
			std::uint64_t last_hint_ms{};
			std::uint64_t last_pickup_ms{};
			std::uint64_t last_mode_ms{};
			std::uint64_t last_action_ms{};
			hint_kind last_pickup_kind{hint_kind::none};
			int last_mode_id{0};
			int last_action_key{int(hud_prompts::key::count)};
			bool ready{};
		};
		inline thread_local gpu_state gpu;

		inline std::uint32_t rgba(unsigned r, unsigned g, unsigned b, unsigned a = 255) noexcept
		{
			return (std::min(r, 255u)) | (std::min(g, 255u) << 8) | (std::min(b, 255u) << 16) | (std::min(a, 255u) << 24);
		}

		inline std::uint32_t blend_px(std::uint32_t dst, std::uint32_t src) noexcept
		{
			const unsigned sa = (src >> 24) & 0xffu;
			if (sa == 0) return dst;
			if (sa == 255) return src;
			const unsigned da = (dst >> 24) & 0xffu;
			const unsigned inv = 255u - sa;
			const unsigned r = (((src & 0xffu) * sa) + ((dst & 0xffu) * inv)) / 255u;
			const unsigned g = ((((src >> 8) & 0xffu) * sa) + (((dst >> 8) & 0xffu) * inv)) / 255u;
			const unsigned b = ((((src >> 16) & 0xffu) * sa) + (((dst >> 16) & 0xffu) * inv)) / 255u;
			const unsigned a = sa + (da * inv) / 255u;
			return rgba(r, g, b, a);
		}

		inline std::array<std::uint8_t, 7> glyph(char c) noexcept
		{
			if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
			switch (c)
			{
			case '0': return {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E};
			case '1': return {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E};
			case '2': return {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F};
			case '3': return {0x1F,0x02,0x04,0x06,0x01,0x11,0x0E};
			case '4': return {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02};
			case '5': return {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E};
			case '6': return {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E};
			case '7': return {0x1F,0x01,0x02,0x04,0x08,0x08,0x08};
			case '8': return {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E};
			case '9': return {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C};
			case 'A': return {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11};
			case 'B': return {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E};
			case 'C': return {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E};
			case 'D': return {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C};
			case 'E': return {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F};
			case 'F': return {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10};
			case 'G': return {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F};
			case 'H': return {0x11,0x11,0x11,0x1F,0x11,0x11,0x11};
			case 'I': return {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E};
			case 'J': return {0x07,0x02,0x02,0x02,0x02,0x12,0x0C};
			case 'K': return {0x11,0x12,0x14,0x18,0x14,0x12,0x11};
			case 'L': return {0x10,0x10,0x10,0x10,0x10,0x10,0x1F};
			case 'M': return {0x11,0x1B,0x15,0x15,0x11,0x11,0x11};
			case 'N': return {0x11,0x19,0x15,0x13,0x11,0x11,0x11};
			case 'O': return {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E};
			case 'P': return {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10};
			case 'Q': return {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D};
			case 'R': return {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11};
			case 'S': return {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E};
			case 'T': return {0x1F,0x04,0x04,0x04,0x04,0x04,0x04};
			case 'U': return {0x11,0x11,0x11,0x11,0x11,0x11,0x0E};
			case 'V': return {0x11,0x11,0x11,0x11,0x11,0x0A,0x04};
			case 'W': return {0x11,0x11,0x11,0x15,0x15,0x1B,0x11};
			case 'X': return {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11};
			case 'Y': return {0x11,0x11,0x0A,0x04,0x04,0x04,0x04};
			case 'Z': return {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F};
			case '/': return {0x01,0x02,0x02,0x04,0x08,0x08,0x10};
			case '-': return {0x00,0x00,0x00,0x1F,0x00,0x00,0x00};
			case '+': return {0x00,0x04,0x04,0x1F,0x04,0x04,0x00};
			case ':': return {0x00,0x04,0x04,0x00,0x04,0x04,0x00};
			case '.': return {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C};
			case ',': return {0x00,0x00,0x00,0x00,0x04,0x04,0x08};
			case '!': return {0x04,0x04,0x04,0x04,0x04,0x00,0x04};
			case '&': return {0x0C,0x12,0x14,0x08,0x15,0x12,0x0D};
			case '(': return {0x02,0x04,0x08,0x08,0x08,0x04,0x02};
			case ')': return {0x08,0x04,0x02,0x02,0x02,0x04,0x08};
			case '=': return {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00};
			default:  return {0,0,0,0,0,0,0};
			}
		}

		struct canvas
		{
			std::vector<std::uint32_t>& px;
			int w{}, h{};

			void fill(int x0, int y0, int rw, int rh, std::uint32_t col) noexcept
			{
				const int x1 = std::min(w, x0 + rw);
				const int y1 = std::min(h, y0 + rh);
				x0 = std::max(0, x0);
				y0 = std::max(0, y0);
				for (int y = y0; y < y1; ++y)
					for (int x = x0; x < x1; ++x)
					{
						auto& d = px[std::size_t(y) * w + std::size_t(x)];
						d = blend_px(d, col);
					}
			}

			void border(int x0, int y0, int rw, int rh, int t, std::uint32_t col) noexcept
			{
				fill(x0, y0, rw, t, col);
				fill(x0, y0 + rh - t, rw, t, col);
				fill(x0, y0, t, rh, col);
				fill(x0 + rw - t, y0, t, rh, col);
			}

			void circle(int cx, int cy, int r, std::uint32_t col) noexcept
			{
				const int r2 = r * r;
				for (int y = std::max(0, cy - r); y <= std::min(h - 1, cy + r); ++y)
					for (int x = std::max(0, cx - r); x <= std::min(w - 1, cx + r); ++x)
					{
						const int dx = x - cx, dy = y - cy;
						if (dx * dx + dy * dy <= r2)
						{
							auto& d = px[std::size_t(y) * w + std::size_t(x)];
							d = blend_px(d, col);
						}
					}
			}

			void ring(int cx, int cy, int r, int thick, std::uint32_t col) noexcept
			{
				const int ro = r + thick / 2;
				const int ri = std::max(0, r - (thick - thick / 2));
				const int ro2 = ro * ro, ri2 = ri * ri;
				for (int y = std::max(0, cy - ro); y <= std::min(h - 1, cy + ro); ++y)
					for (int x = std::max(0, cx - ro); x <= std::min(w - 1, cx + ro); ++x)
					{
						const int dx = x - cx, dy = y - cy;
						const int d2 = dx * dx + dy * dy;
						if (d2 <= ro2 && d2 >= ri2)
						{
							auto& d = px[std::size_t(y) * w + std::size_t(x)];
							d = blend_px(d, col);
						}
					}
			}

			void ellipse_ring(int cx, int cy, int rx, int ry, int thick, std::uint32_t col) noexcept
			{
				const int mx = rx + thick, my = ry + thick;
				for (int y = std::max(0, cy - my); y <= std::min(h - 1, cy + my); ++y)
					for (int x = std::max(0, cx - mx); x <= std::min(w - 1, cx + mx); ++x)
					{
						const float nx = float(x - cx) / float(rx);
						const float ny = float(y - cy) / float(ry);
						const float d = std::sqrt(nx * nx + ny * ny);
						const float half_t = float(thick) * 0.5f / float(std::min(rx, ry));
						if (std::abs(d - 1.f) <= half_t)
						{
							auto& dst = px[std::size_t(y) * w + std::size_t(x)];
							dst = blend_px(dst, col);
						}
					}
			}

			void line(float x0, float y0, float x1, float y1, float thick, std::uint32_t col) noexcept
			{
				const float dx = x1 - x0, dy = y1 - y0;
				const int n = std::max(1, int(std::ceil(std::max(std::abs(dx), std::abs(dy)))));
				const int r = std::max(0, int(thick * 0.5f));
				for (int i = 0; i <= n; ++i)
				{
					const float t = float(i) / float(n);
					fill(int(std::lround(x0 + dx * t)) - r, int(std::lround(y0 + dy * t)) - r, r * 2 + 1, r * 2 + 1, col);
				}
			}

			void text(int x, int y, const char* s, int scale, std::uint32_t col) noexcept
			{
				int cx = x;
				for (const char* p = s; *p; ++p)
				{
					const auto g = glyph(*p);
					for (int row = 0; row < 7; ++row)
						for (int ci = 0; ci < 5; ++ci)
							if (g[std::size_t(row)] & (1u << (4 - ci)))
								fill(cx + ci * scale, y + row * scale, scale, scale, col);
					cx += 6 * scale;
				}
			}

			void text_center(int cx, int y, const char* s, int scale, std::uint32_t col) noexcept
			{
				const int len = int(std::strlen(s));
				const int tw = len > 0 ? (len * 6 - 1) * scale : 0;
				text(cx - tw / 2, y, s, scale, col);
			}
		};

		struct control_highlights
		{
			bool l_stick{}, r_stick{};
			bool l_trig{}, r_trig{};
			bool l_grip{}, r_grip{};
			bool btn_x{}, btn_y{}, btn_a{}, btn_b{};
		};

		inline control_highlights highlights_for_step(int step) noexcept
		{
			control_highlights h{};
			switch (step)
			{
			case 0: h.l_stick = h.r_stick = true; break;
			case 1: h.l_grip = h.r_grip = true; break;
			case 2: h.l_grip = h.r_grip = true; break;
			case 3: h.l_grip = h.r_grip = true; break;
			case 4: h.l_trig = h.r_trig = true; break;
			case 5: h.btn_a = true; break;
			case 6: h.btn_y = h.btn_b = h.l_grip = true; break;
			case 7: h.btn_a = h.l_stick = h.r_stick = true; break;
			case 8: h.btn_x = true; break;
			default: break;
			}
			return h;
		}

		inline float analog_or_digital(const controller_input::analog_value& a, const controller_input::digital_action& d) noexcept
		{
			if (a.active && std::isfinite(a.value))
				return std::clamp(a.value, 0.f, 1.f);
			return (d.active && d.down) ? 1.f : 0.f;
		}

		inline hud_controller::family active_controller_family(const controller_input::frame& input) noexcept
		{
			if (controller_dvar)
			{
				switch (controller_dvar->current.integer)
				{
				case 1: return hud_controller::family::quest3;
				case 2: return hud_controller::family::pico;
				case 3: return hud_controller::family::steam_frame;
				case 4: return hud_controller::family::index;
				default: break;
				}
			}
			const auto fam = hud_controller::active_family(input.source.backend);
			return fam != hud_controller::family::generic_touch ? fam : hud_controller::current_family();
		}

		inline const char* controller_badge_label(hud_controller::family fam) noexcept
		{
			switch (fam)
			{
			case hud_controller::family::quest3: return "QUEST 3";
			case hud_controller::family::pico: return "PICO 4 / PICO";
			case hud_controller::family::steam_frame: return "STEAM FRAME";
			case hud_controller::family::index: return "VALVE INDEX";
			case hud_controller::family::vive: return "VIVE";
			default: return "QUEST 3 / TOUCH";
			}
		}

		inline void draw_controller(canvas& c, int cx, int cy, bool is_right,
			const controller_input::frame& input, const control_highlights& hl, float pulse,
			hud_controller::family fam) noexcept
		{
			const int side = is_right ? 1 : 0;
			const std::uint32_t body = rgba(26, 36, 46, 235);
			const std::uint32_t body_hi = rgba(46, 62, 76, 240);
			const std::uint32_t ring_col = rgba(88, 128, 152, 235);
			const std::uint32_t outline = rgba(120, 165, 192, 220);
			const std::uint32_t amber = rgba(255, 196, 48, 255);
			const std::uint32_t green = rgba(96, 255, 148, 255);
			const std::uint32_t dim = rgba(52, 68, 82, 240);
			const std::uint32_t white = rgba(235, 245, 252, 255);
			const std::uint32_t p_alpha = unsigned(120.f + 135.f * pulse);
			const std::uint32_t pulse_col = rgba(255, 200, 46, p_alpha);

			// Silhouette adapted per controller family
			if (fam == hud_controller::family::pico)
			{
				// Pico diagonal tracking halo + accent strip
				c.ellipse_ring(cx + (is_right ? 6 : -6), cy - 40, 40, 30, 5, rgba(76, 178, 225, 235));
				c.ellipse_ring(cx + (is_right ? 6 : -6), cy - 40, 40, 30, 1, outline);
				c.fill(cx - 22, cy - 35, 44, 4, rgba(76, 204, 245, 220));
			}
			else if (fam == hud_controller::family::quest3 || fam == hud_controller::family::steam_frame)
			{
				// Sleek ringless flat-top faceplate
				c.fill(cx - 28, cy - 38, 56, 8, rgba(34, 48, 60, 240));
				c.border(cx - 28, cy - 38, 56, 8, 1, outline);
				if (fam == hud_controller::family::steam_frame)
				{
					// Top shoulder bumper bar (LB / RB)
					const int bmx = is_right ? cx + 6 : cx - 28;
					c.fill(bmx, cy - 46, 22, 6, rgba(64, 96, 120, 240));
					c.border(bmx, cy - 46, 22, 6, 1, outline);
					c.text_center(bmx + 11, cy - 58, is_right ? "RB" : "LB", 1, rgba(160, 215, 240, 220));
				}
			}
			else
			{
				// Tracking halo ring (classic Touch / Index)
				c.ellipse_ring(cx, cy - 42, 42, 24, 5, ring_col);
				c.ellipse_ring(cx, cy - 42, 42, 24, 1, outline);
			}

			// Curved ergonomic grip handle
			c.fill(cx - 18, cy + 16, 36, 62, body);
			c.border(cx - 18, cy + 16, 36, 62, 2, outline);
			c.fill(cx - 12, cy + 76, 24, 8, body_hi);

			// Upper faceplate
			c.circle(cx, cy - 4, 34, body);
			c.ring(cx, cy - 4, 34, 2, outline);
			c.circle(cx, cy - 4, 30, body_hi);

			// Labels L / R
			c.text_center(cx, cy - 82, is_right ? "R" : "L", 2, rgba(160, 215, 240, 255));

			// Thumbstick (outer-lower side on faceplate)
			const int stick_x = cx + (is_right ? -12 : 12);
			const int stick_y = cy - 12;
			const bool stick_hl = is_right ? hl.r_stick : hl.l_stick;
			const auto& stick_val = is_right ? input.turn : input.move;
			const bool stick_moved = std::hypot(stick_val[0], stick_val[1]) > 0.25f;
			if (stick_hl)
				c.ring(stick_x, stick_y, 17, 3, pulse_col);
			c.circle(stick_x, stick_y, 13, dim);
			c.ring(stick_x, stick_y, 13, 2, stick_moved ? green : (stick_hl ? amber : outline));
			const int dot_x = stick_x + int(std::lround(std::clamp(stick_val[0], -1.f, 1.f) * 7.f));
			const int dot_y = stick_y - int(std::lround(std::clamp(stick_val[1], -1.f, 1.f) * 7.f));
			c.circle(dot_x, dot_y, 5, stick_moved ? green : white);

			// Face buttons adapted per controller family
			const bool top_hl = is_right ? hl.btn_b : hl.btn_y;
			const bool bot_hl = is_right ? hl.btn_a : hl.btn_x;
			const bool top_down = input.secondary[side].active && input.secondary[side].down;
			const bool bot_down = is_right
				? ((input.primary[1].active && input.primary[1].down) || (input.jump.active && input.jump.down))
				: ((input.primary[0].active && input.primary[0].down) || (input.menu_recenter.active && input.menu_recenter.down));

			if (fam == hud_controller::family::steam_frame && !is_right)
			{
				// Steam Frame left controller: 4-way D-Pad (UP = secondary, DN = recenter/menu)
				const int dx = cx - 14;
				const int dy = cy - 2;
				c.fill(dx - 4, dy - 14, 8, 28, dim);
				c.fill(dx - 14, dy - 4, 28, 8, dim);
				c.border(dx - 4, dy - 14, 8, 28, 1, outline);
				c.border(dx - 14, dy - 4, 28, 8, 1, outline);
				// Highlight UP arm
				if (top_hl) c.border(dx - 6, dy - 16, 12, 13, 2, pulse_col);
				if (top_down || top_hl) c.fill(dx - 3, dy - 13, 6, 9, top_down ? green : amber);
				c.text_center(dx, dy - 26, "UP", 1, top_down ? green : (top_hl ? amber : white));
				// Highlight DN arm
				if (bot_hl) c.border(dx - 6, dy + 3, 12, 13, 2, pulse_col);
				if (bot_down || bot_hl) c.fill(dx - 3, dy + 4, 6, 9, bot_down ? green : amber);
				c.text_center(dx, dy + 18, "DN", 1, bot_down ? green : (bot_hl ? amber : white));
			}
			else if (fam == hud_controller::family::steam_frame && is_right)
			{
				// Steam Frame right controller: ABXY diamond (B right, A bottom, Y top, X left)
				const int fx = cx + 13;
				const int fy = cy - 2;
				// Y (top) & X (left) passive buttons
				c.circle(fx, fy - 12, 5, dim);
				c.text_center(fx, fy - 15, "Y", 1, rgba(160, 185, 200, 220));
				c.circle(fx - 11, fy, 5, dim);
				c.text_center(fx - 11, fy - 3, "X", 1, rgba(160, 185, 200, 220));
				// B (right) active secondary
				if (top_hl) c.ring(fx + 11, fy, 8, 3, pulse_col);
				c.circle(fx + 11, fy, 6, top_down ? green : (top_hl ? rgba(130, 96, 20) : dim));
				c.text_center(fx + 11, fy - 3, "B", 1, top_down ? rgba(10, 20, 12) : white);
				// A (bottom) active primary
				if (bot_hl) c.ring(fx, fy + 12, 8, 3, pulse_col);
				c.circle(fx, fy + 12, 6, bot_down ? green : (bot_hl ? rgba(130, 96, 20) : dim));
				c.text_center(fx, fy + 9, "A", 1, bot_down ? rgba(10, 20, 12) : white);
			}
			else
			{
				// Quest 3 / Pico / Generic Touch (L=X/Y, R=A/B) or Index (A/B on both hands)
				const int bx = cx + (is_right ? 14 : -14);
				const int top_y = cy - 12;
				const int bot_y = cy + 8;
				const bool show_ab = is_right || fam == hud_controller::family::index;

				if (top_hl) c.ring(bx, top_y, 11, 3, pulse_col);
				c.circle(bx, top_y, 8, top_down ? green : (top_hl ? rgba(130, 96, 20) : dim));
				c.text_center(bx, top_y - 3, show_ab ? "B" : "Y", 1, top_down ? rgba(10, 20, 12) : white);

				if (bot_hl) c.ring(bx, bot_y, 11, 3, pulse_col);
				c.circle(bx, bot_y, 8, bot_down ? green : (bot_hl ? rgba(130, 96, 20) : dim));
				c.text_center(bx, bot_y - 3, show_ab ? "A" : "X", 1, bot_down ? rgba(10, 20, 12) : white);
			}

			// Index trigger (LT / RT) with live analog fill meter
			const float trig_v = analog_or_digital(input.trigger_analog[side], input.trigger[side]);
			const bool trig_hl = is_right ? hl.r_trig : hl.l_trig;
			const int trig_x = is_right ? cx + 46 : cx - 64;
			const int trig_y = cy - 42;
			if (trig_hl)
			{
				c.border(trig_x - 3, trig_y - 3, 24, 52, 2, pulse_col);
				c.line(float(is_right ? trig_x - 2 : trig_x + 20), float(trig_y + 18),
					float(is_right ? cx + 26 : cx - 26), float(cy - 18), 2.f, pulse_col);
			}
			c.fill(trig_x, trig_y, 18, 46, rgba(16, 22, 28, 240));
			c.border(trig_x, trig_y, 18, 46, 2, trig_v > 0.25f ? green : (trig_hl ? amber : outline));
			const int trig_fill = int(std::lround(trig_v * 42.f));
			if (trig_fill > 0)
				c.fill(trig_x + 2, trig_y + 44 - trig_fill, 14, trig_fill, trig_v > 0.5f ? green : amber);
			c.text_center(trig_x + 9, trig_y - 12, is_right ? "RT" : "LT", 1, trig_hl ? amber : white);

			// Side grip trigger (LG / RG) with live analog squeeze meter
			const float grip_v = analog_or_digital(input.squeeze_analog[side], input.squeeze[side]);
			const bool grip_hl = is_right ? hl.r_grip : hl.l_grip;
			const int grip_x = is_right ? cx + 32 : cx - 50;
			const int grip_y = cy + 24;
			if (grip_hl)
			{
				c.border(grip_x - 3, grip_y - 3, 24, 52, 2, pulse_col);
				c.line(float(is_right ? grip_x - 2 : grip_x + 20), float(grip_y + 22),
					float(is_right ? cx + 18 : cx - 18), float(cy + 46), 2.f, pulse_col);
			}
			// Paddle silhouette on handle side
			c.fill(is_right ? cx + 18 : cx - 25, cy + 30, 7, 34, grip_v > 0.2f ? green : (grip_hl ? amber : ring_col));
			c.fill(grip_x, grip_y, 18, 46, rgba(16, 22, 28, 240));
			c.border(grip_x, grip_y, 18, 46, 2, grip_v > 0.25f ? green : (grip_hl ? amber : outline));
			const int grip_fill = int(std::lround(grip_v * 42.f));
			if (grip_fill > 0)
				c.fill(grip_x + 2, grip_y + 44 - grip_fill, 14, grip_fill, grip_v > 0.5f ? green : amber);
			c.text_center(grip_x + 9, grip_y + 50, is_right ? "RG" : "LG", 1, grip_hl ? amber : white);
		}

		inline void draw_body_zones(canvas& c, int cx, int cy,
			bool highlight_holsters, bool highlight_vest, bool fr, float pulse) noexcept
		{
			const std::uint32_t body = rgba(26, 38, 48, 235);
			const std::uint32_t plate = rgba(36, 52, 64, 240);
			const std::uint32_t outline = rgba(105, 152, 180, 225);
			const std::uint32_t cyan = rgba(76, 204, 245, 255);
			const std::uint32_t amber = rgba(255, 198, 52, 255);
			const std::uint32_t green = rgba(96, 255, 148, 255);
			const std::uint32_t white = rgba(235, 245, 252, 255);
			const std::uint32_t dim = rgba(135, 162, 180, 255);
			const std::uint32_t p_col = rgba(255, 200, 46, unsigned(125.f + 130.f * pulse));
			const std::uint32_t g_col = rgba(96, 255, 148, unsigned(120.f + 120.f * pulse));

			// Helmet & head
			c.circle(cx, cy - 68, 20, body);
			c.ring(cx, cy - 68, 20, 2, outline);
			c.fill(cx - 18, cy - 78, 36, 10, plate);
			c.border(cx - 18, cy - 78, 36, 10, 1, outline);
			// Visor / NVG eyes bar
			c.fill(cx - 12, cy - 66, 24, 6, highlight_vest ? g_col : rgba(60, 88, 106, 230));

			// Shoulders & arms
			c.fill(cx - 56, cy - 42, 112, 22, body);
			c.border(cx - 56, cy - 42, 112, 22, 2, outline);
			// Left & Right upper/lower arms
			c.fill(cx - 60, cy - 22, 20, 74, body);
			c.border(cx - 60, cy - 22, 20, 74, 2, outline);
			c.fill(cx + 40, cy - 22, 20, 74, body);
			c.border(cx + 40, cy - 22, 20, 74, 2, outline);

			// 3D Wristband cuff on left forearm
			c.fill(cx - 61, cy + 28, 22, 10, highlight_vest ? green : rgba(62, 128, 76, 220));
			c.border(cx - 61, cy + 28, 22, 10, 1, highlight_vest ? white : outline);

			// Torso / tactical plate carrier
			c.fill(cx - 38, cy - 40, 76, 92, plate);
			c.border(cx - 38, cy - 40, 76, 92, 2, outline);
			// Waist belt & hips
			c.fill(cx - 40, cy + 50, 80, 14, rgba(46, 56, 48, 240));
			c.border(cx - 40, cy + 50, 80, 14, 2, outline);
			c.fill(cx - 34, cy + 64, 68, 26, body);
			c.border(cx - 34, cy + 64, 68, 26, 2, outline);

			if (highlight_holsters)
			{
				// Left shoulder primary holster
				c.ring(cx - 38, cy - 36, 13, 3, p_col);
				c.circle(cx - 38, cy - 36, 7, amber);
				c.line(float(cx - 50), float(cy - 36), float(cx - 105), float(cy - 56), 2.f, amber);
				c.text(28, cy - 68, fr ? "EPAULE G: ARME 1" : "L-SHLD: PRIMARY 1", 2, amber);
				c.text(28, cy - 48, fr ? "(GRIP LG / RG)" : "(GRIP LG / RG)", 1, dim);

				// Right shoulder primary holster
				c.ring(cx + 38, cy - 36, 13, 3, p_col);
				c.circle(cx + 38, cy - 36, 7, amber);
				c.line(float(cx + 50), float(cy - 36), float(cx + 105), float(cy - 56), 2.f, amber);
				c.text(cx + 108, cy - 68, fr ? "EPAULE D: ARME 2" : "R-SHLD: PRIMARY 2", 2, amber);
				c.text(cx + 108, cy - 48, fr ? "(DOUBLE HOLSTER)" : "(DUAL HOLSTER)", 1, dim);

				// Waist magazine pouch
				c.ring(cx - 16, cy + 56, 10, 2, g_col);
				c.circle(cx - 16, cy + 56, 5, green);
				c.line(float(cx - 26), float(cy + 56), float(cx - 102), float(cy + 40), 2.f, green);
				c.text(28, cy + 28, fr ? "CEINTURE: CHARGEURS" : "WAIST: MAGAZINES", 2, green);
				c.text(28, cy + 48, fr ? "(GRIP MAIN LIBRE)" : "(OFF-HAND GRIP)", 1, dim);

				// Hip sidearm holster
				c.ring(cx + 34, cy + 72, 11, 3, p_col);
				c.circle(cx + 34, cy + 72, 6, cyan);
				c.line(float(cx + 46), float(cy + 72), float(cx + 105), float(cy + 44), 2.f, cyan);
				c.text(cx + 108, cy + 32, fr ? "HANCHE: PISTOLET" : "HIP: SIDEARM", 2, cyan);
				c.text(cx + 108, cy + 52, fr ? "(GRIP D / G)" : "(GRIP R / L)", 1, dim);
			}
			else if (highlight_vest)
			{
				// NVG helmet
				c.ring(cx, cy - 66, 15, 2, g_col);
				c.line(float(cx + 16), float(cy - 66), float(cx + 104), float(cy - 68), 2.f, green);
				c.text(cx + 108, cy - 80, fr ? "YEUX: NVG" : "EYES: NVG", 2, green);
				c.text(cx + 108, cy - 60, fr ? "(GRIP PRES DU CASQUE)" : "(GRIP NEAR HELMET)", 1, dim);

				// Chest vest slots (Frag / Tac / Claymore / Air-support laser)
				c.ring(cx - 14, cy - 10, 9, 2, p_col);
				c.circle(cx - 14, cy - 10, 5, amber);
				c.ring(cx + 14, cy - 10, 9, 2, p_col);
				c.circle(cx + 14, cy - 10, 5, amber);
				c.ring(cx + 22, cy + 16, 9, 2, p_col);
				c.circle(cx + 22, cy + 16, 5, cyan);

				c.line(float(cx - 24), float(cy - 10), float(cx - 104), float(cy - 44), 2.f, amber);
				c.text(28, cy - 56, fr ? "GILET: GRENADES" : "VEST: GRENADES", 2, amber);
				c.text(28, cy - 36, fr ? "FRG/TAC (GRIP + RT)" : "FRG/TAC (GRIP + RT)", 1, dim);

				c.line(float(cx + 32), float(cy + 16), float(cx + 104), float(cy + 16), 2.f, cyan);
				c.text(cx + 108, cy + 4, fr ? "TORSE: CLAYMORE" : "CHEST: CLAYMORE", 2, cyan);
				c.text(cx + 108, cy + 24, fr ? "& LASER AERIEN" : "& AIR SUPPORT LASER", 1, dim);

				// 3D curved forearm wristband
				c.ring(cx - 50, cy + 33, 14, 3, g_col);
				c.line(float(cx - 62), float(cy + 33), float(cx - 104), float(cy + 40), 2.f, green);
				c.text(28, cy + 28, fr ? "BRASSARD 3D: HUD" : "3D WRISTBAND: HUD", 2, green);
				c.text(28, cy + 48, fr ? "AMMO / VIT / NAV" : "AMMO / VIT / NAV", 1, dim);
			}
		}

		struct sprite
		{
			bool attempted{};
			bool valid{};
			int w{}, h{};
			std::vector<std::uint32_t> rgba_pixels;
		};

		inline sprite& get_sprite(int slot) noexcept
		{
			static std::array<sprite, 4> cache{};
			static constexpr std::array<const char*, 4> names{
				"controller_quest3.png",
				"controller_pico4.png",
				"controller_steam_frame.png",
				"soldier_gear_zones.png"
			};
			if (slot < 0 || slot >= 4) return cache[0];
			auto& sp = cache[std::size_t(slot)];
			if (sp.attempted) return sp;
			sp.attempted = true;
			std::string file;
			const char* fname = names[std::size_t(slot)];
			std::string exe_dir;
			char mod_path[MAX_PATH]{};
			if (const DWORD len = GetModuleFileNameA(nullptr, mod_path, MAX_PATH); len > 0 && len < MAX_PATH)
			{
				exe_dir.assign(mod_path, len);
				const auto slash = exe_dir.find_last_of("\\/");
				if (slash != std::string::npos) exe_dir.resize(slash);
				else exe_dir.clear();
			}
			std::vector<std::string> paths{
				std::string{"vr_tutorial/"} + fname,
				std::string{"overlord-mwr/vr_tutorial/"} + fname,
				std::string{"h2-mod/vr_tutorial/"} + fname
			};
			if (!exe_dir.empty())
			{
				paths.push_back(exe_dir + "/vr_tutorial/" + fname);
				paths.push_back(exe_dir + "/overlord-mwr/vr_tutorial/" + fname);
				paths.push_back(exe_dir + "/h2-mod/vr_tutorial/" + fname);
			}
			bool read_ok = false;
			for (const auto& p : paths)
			{
				if (utils::io::read_file(p, &file) && !file.empty())
				{
					read_ok = true;
					break;
				}
			}
			if (!read_ok)
			{
				console::warn("[VR Tutorial] Missing visual asset: %s\n", fname);
				return sp;
			}
			const utils::image img(file);
			const int w = img.get_width(), h = img.get_height();
			if (w <= 0 || h <= 0 || w > 2048 || h > 2048) return sp;
			const auto& data = img.get_data();
			const std::size_t count = std::size_t(w) * std::size_t(h);
			if (data.size() < count * 4) return sp;
			sp.w = w;
			sp.h = h;
			sp.rgba_pixels.resize(count);
			const auto* bytes = reinterpret_cast<const std::uint8_t*>(data.data());
			for (std::size_t i = 0; i < count; ++i)
			{
				const std::uint32_t r = bytes[i * 4 + 0];
				const std::uint32_t g = bytes[i * 4 + 1];
				const std::uint32_t b = bytes[i * 4 + 2];
				const std::uint32_t a = bytes[i * 4 + 3];
				sp.rgba_pixels[i] = rgba(r, g, b, a);
			}
			sp.valid = true;
			return sp;
		}

		inline void blit_sprite(canvas& c, const sprite& sp, int dx, int dy, int dw, int dh) noexcept
		{
			if (!sp.valid || sp.w <= 0 || sp.h <= 0 || dw <= 0 || dh <= 0) return;
			for (int y = 0; y < dh; ++y)
			{
				const int py = dy + y;
				if (py < 0 || py >= c.h) continue;
				const int sy = std::min(sp.h - 1, (y * sp.h) / dh);
				for (int x = 0; x < dw; ++x)
				{
					const int px = dx + x;
					if (px < 0 || px >= c.w) continue;
					const int sx = std::min(sp.w - 1, (x * sp.w) / dw);
					c.px[std::size_t(py) * c.w + px] = sp.rgba_pixels[std::size_t(sy) * sp.w + sx];
				}
			}
		}

		struct ctrl_uv
		{
			float l_stick[2], r_stick[2];
			float btn_y[2], btn_x[2], btn_b[2], btn_a[2];
			float l_trig[2], r_trig[2];
			float l_grip[2], r_grip[2];
		};

		inline ctrl_uv uv_for_family(hud_controller::family fam) noexcept
		{
			if (fam == hud_controller::family::pico)
				return {{0.322f, 0.342f}, {0.678f, 0.342f},
				        {0.376f, 0.340f}, {0.354f, 0.415f}, {0.622f, 0.340f}, {0.644f, 0.415f},
				        {0.427f, 0.455f}, {0.573f, 0.455f},
				        {0.397f, 0.625f}, {0.602f, 0.625f}};
			if (fam == hud_controller::family::steam_frame)
				return {{0.333f, 0.285f}, {0.654f, 0.285f},
				        {0.264f, 0.258f}, {0.268f, 0.335f}, {0.742f, 0.300f}, {0.715f, 0.345f},
				        {0.184f, 0.405f}, {0.818f, 0.405f},
				        {0.296f, 0.575f}, {0.692f, 0.575f}};
			return {{0.243f, 0.255f}, {0.745f, 0.255f},
			        {0.320f, 0.278f}, {0.285f, 0.342f}, {0.678f, 0.278f}, {0.713f, 0.342f},
			        {0.405f, 0.390f}, {0.592f, 0.390f},
			        {0.270f, 0.560f}, {0.725f, 0.560f}};
		}

		inline void draw_orange_callout(canvas& c, int x, int y, int r, float pulse, bool active_now) noexcept
		{
			const std::uint32_t orange = rgba(255, 140, 26, 255);
			const std::uint32_t green = rgba(96, 255, 148, 255);
			const std::uint32_t glow = rgba(255, 140, 26, unsigned(125.f + 130.f * pulse));
			const int outer = r + 3 + int(std::lround(5.f * pulse));
			c.ring(x, y, outer, 3, active_now ? green : glow);
			c.ring(x, y, r, 4, active_now ? green : orange);
			c.circle(x, y, std::max(2, r / 4), active_now ? green : rgba(255, 224, 140, 210));
		}

		inline void draw_pill(canvas& c, int cx, int y, int w, int h, const char* label,
			std::uint32_t border_col, std::uint32_t text_col, int scale = 1,
			std::uint32_t fill_col = rgba(22, 32, 44, 240)) noexcept
		{
			const int x0 = cx - w / 2;
			c.fill(x0, y, w, h, fill_col);
			c.border(x0, y, w, h, 2, border_col);
			const int text_y = y + (h - 7 * scale) / 2;
			c.text_center(cx, text_y, label, scale, text_col);
		}

		inline void draw_arrow_right(canvas& c, int x0, int x1, int cy, std::uint32_t col) noexcept
		{
			c.line(float(x0), float(cy), float(x1), float(cy), 2.f, col);
			c.line(float(x1 - 5), float(cy - 5), float(x1), float(cy), 2.f, col);
			c.line(float(x1 - 5), float(cy + 5), float(x1), float(cy), 2.f, col);
		}

		inline void draw_arrow_down(canvas& c, int cx, int y0, int y1, std::uint32_t col) noexcept
		{
			c.line(float(cx), float(y0), float(cx), float(y1), 2.f, col);
			c.line(float(cx - 5), float(y1 - 5), float(cx), float(y1), 2.f, col);
			c.line(float(cx + 5), float(y1 - 5), float(cx), float(y1), 2.f, col);
		}

		inline void draw_side_meters(canvas& c, bool is_right, const controller_input::frame& input,
			const control_highlights& hl, bool fr, float pulse) noexcept
		{
			const int side = is_right ? 1 : 0;
			const int panel_x = is_right ? 552 : 12;
			const int panel_w_s = 76;
			const std::uint32_t orange = rgba(255, 140, 26, 255);
			const std::uint32_t green = rgba(96, 255, 148, 255);
			const std::uint32_t cyan = rgba(76, 204, 245, 255);
			const std::uint32_t outline = rgba(95, 138, 162, 220);
			const std::uint32_t white = rgba(235, 245, 252, 255);
			const std::uint32_t pulse_col = rgba(255, 140, 26, unsigned(130.f + 125.f * pulse));

			c.fill(panel_x, 49, panel_w_s, 252, rgba(14, 22, 30, 232));
			c.border(panel_x, 49, panel_w_s, 252, 2, outline);

			const char* hand_lbl = is_right
				? (fr ? "DROITE" : "RIGHT")
				: (fr ? "GAUCHE" : "LEFT");
			c.text_center(panel_x + panel_w_s / 2, 58, hand_lbl, 1, cyan);
			c.fill(panel_x + 8, 70, panel_w_s - 16, 1, rgba(70, 110, 132, 180));

			const float trig_v = analog_or_digital(input.trigger_analog[side], input.trigger[side]);
			const bool trig_hl = is_right ? hl.r_trig : hl.l_trig;
			const int tx = panel_x + 11;
			const int gx = panel_x + 43;
			const int by = 92;
			const int bh = 128;
			if (trig_hl) c.border(tx - 3, by - 3, 28, bh + 6, 2, pulse_col);
			c.fill(tx, by, 22, bh, rgba(10, 16, 22, 245));
			c.border(tx, by, 22, bh, 2, trig_v > 0.25f ? green : (trig_hl ? orange : outline));
			const int tfill = int(std::lround(trig_v * float(bh - 4)));
			if (tfill > 0) c.fill(tx + 2, by + bh - 2 - tfill, 18, tfill, trig_v > 0.5f ? green : orange);
			c.text_center(tx + 11, by - 13, is_right ? "RT" : "LT", 1, trig_hl ? orange : white);

			const float grip_v = analog_or_digital(input.squeeze_analog[side], input.squeeze[side]);
			const bool grip_hl = is_right ? hl.r_grip : hl.l_grip;
			if (grip_hl) c.border(gx - 3, by - 3, 28, bh + 6, 2, pulse_col);
			c.fill(gx, by, 22, bh, rgba(10, 16, 22, 245));
			c.border(gx, by, 22, bh, 2, grip_v > 0.25f ? green : (grip_hl ? orange : outline));
			const int gfill = int(std::lround(grip_v * float(bh - 4)));
			if (gfill > 0) c.fill(gx + 2, by + bh - 2 - gfill, 18, gfill, grip_v > 0.5f ? green : orange);
			c.text_center(gx + 11, by - 13, is_right ? "RG" : "LG", 1, grip_hl ? orange : white);

			const auto& sv = is_right ? input.turn : input.move;
			const bool s_hl = is_right ? hl.r_stick : hl.l_stick;
			const int scx = panel_x + panel_w_s / 2;
			const int scy = 262;
			c.circle(scx, scy, 20, rgba(22, 34, 44, 240));
			c.ring(scx, scy, 20, 2, std::hypot(sv[0], sv[1]) > 0.25f ? green : (s_hl ? orange : outline));
			const int sdx = scx + int(std::lround(std::clamp(sv[0], -1.f, 1.f) * 11.f));
			const int sdy = scy - int(std::lround(std::clamp(sv[1], -1.f, 1.f) * 11.f));
			c.circle(sdx, sdy, 5, std::hypot(sv[0], sv[1]) > 0.25f ? green : white);
		}

		inline void draw_studio_controllers(canvas& c, int vx, int vy, int vw, int vh,
			const sprite& sp, hud_controller::family fam, int step,
			const controller_input::frame& input, const control_highlights& hl, float pulse, bool fr) noexcept
		{
			blit_sprite(c, sp, vx, vy, vw, vh);
			c.border(vx, vy, vw, vh, 2, rgba(76, 140, 172, 200));

			const auto uv = uv_for_family(fam);
			const auto px_of = [&](const float p[2]) noexcept -> std::pair<int, int>
			{
				return {vx + int(std::lround(p[0] * float(vw))), vy + int(std::lround(p[1] * float(vh)))};
			};
			const std::uint32_t orange = rgba(255, 140, 26, 255);
			const std::uint32_t white = rgba(240, 248, 255, 255);
			const int shift = int(std::lround(6.f * pulse));

			const auto l_stick_down = std::hypot(input.move[0], input.move[1]) > 0.25f;
			const auto r_stick_down = std::hypot(input.turn[0], input.turn[1]) > 0.25f;
			const auto l_trig_down = analog_or_digital(input.trigger_analog[0], input.trigger[0]) > 0.25f;
			const auto r_trig_down = analog_or_digital(input.trigger_analog[1], input.trigger[1]) > 0.25f;
			const auto l_grip_down = analog_or_digital(input.squeeze_analog[0], input.squeeze[0]) > 0.25f;
			const auto r_grip_down = analog_or_digital(input.squeeze_analog[1], input.squeeze[1]) > 0.25f;
			const bool y_down = input.secondary[0].active && input.secondary[0].down;
			const bool b_down = input.secondary[1].active && input.secondary[1].down;
			const bool x_down = (input.primary[0].active && input.primary[0].down) || (input.menu_recenter.active && input.menu_recenter.down);
			const bool a_down = (input.primary[1].active && input.primary[1].down) || (input.jump.active && input.jump.down);

			if (hl.l_stick) { auto [x, y] = px_of(uv.l_stick); draw_orange_callout(c, x, y, 12, pulse, l_stick_down); }
			if (hl.r_stick) { auto [x, y] = px_of(uv.r_stick); draw_orange_callout(c, x, y, 12, pulse, r_stick_down); }
			if (hl.btn_y)   { auto [x, y] = px_of(uv.btn_y);   draw_orange_callout(c, x, y, 10, pulse, y_down); }
			if (hl.btn_x)   { auto [x, y] = px_of(uv.btn_x);   draw_orange_callout(c, x, y, 10, pulse, x_down); }
			if (hl.btn_b)   { auto [x, y] = px_of(uv.btn_b);   draw_orange_callout(c, x, y, 10, pulse, b_down); }
			if (hl.btn_a)   { auto [x, y] = px_of(uv.btn_a);   draw_orange_callout(c, x, y, 10, pulse, a_down); }
			if (hl.l_trig)  { auto [x, y] = px_of(uv.l_trig);  draw_orange_callout(c, x, y, 12, pulse, l_trig_down); }
			if (hl.r_trig)  { auto [x, y] = px_of(uv.r_trig);  draw_orange_callout(c, x, y, 12, pulse, r_trig_down); }
			if (hl.l_grip)  { auto [x, y] = px_of(uv.l_grip);  draw_orange_callout(c, x, y, 12, pulse, l_grip_down); }
			if (hl.r_grip)  { auto [x, y] = px_of(uv.r_grip);  draw_orange_callout(c, x, y, 12, pulse, r_grip_down); }

			const int cx = vx + vw / 2;
			if (step == 5)
			{
				c.fill(cx - 48, vy + 14, 96, 36, rgba(16, 22, 28, 225));
				c.border(cx - 48, vy + 14, 96, 36, 2, orange);
				c.text_center(cx, vy + 20, "2x A / X", 1, orange);
				c.text_center(cx, vy + 34, "AUTO/3RD/SEMI", 1, white);
			}
			else if (step == 6)
			{
				const int ay = vy + 126 + shift;
				c.line(float(cx), float(vy + 94), float(cx), float(ay), 3.f, orange);
				c.line(float(cx - 8), float(ay - 8), float(cx), float(ay), 3.f, orange);
				c.line(float(cx + 8), float(ay - 8), float(cx), float(ay), 3.f, orange);
				c.text_center(cx, vy + 78, "EJECT + GRIP", 1, orange);
			}
			else if (step == 1)
			{
				c.text_center(cx, vy + 16, fr ? "SAISIR" : "GRAB", 1, orange);
			}
			else if (step == 4)
			{
				c.text_center(cx, vy + 16, fr ? "TIR / M203" : "FIRE / M203", 1, orange);
			}
		}

		inline void draw_studio_soldier(canvas& c, int vx, int vy, int vw, int vh,
			const sprite& sp, bool back_hl, bool front_hl, bool fr, float pulse) noexcept
		{
			blit_sprite(c, sp, vx, vy, vw, vh);
			c.border(vx, vy, vw, vh, 2, rgba(76, 140, 172, 200));
			const std::uint32_t orange = rgba(255, 140, 26, 255);
			const std::uint32_t cyan = rgba(76, 204, 245, 255);
			const std::uint32_t white = rgba(240, 248, 255, 255);
			const auto px = [&](float u) noexcept { return vx + int(std::lround(u * float(vw))); };
			const auto py = [&](float v) noexcept { return vy + int(std::lround(v * float(vh))); };

			c.text_center(48, 60, fr ? "DOS" : "BACK", 1, back_hl ? orange : cyan);
			c.text_center(592, 60, fr ? "FACE" : "FRONT", 1, front_hl ? orange : cyan);

			if (back_hl)
			{
				draw_orange_callout(c, px(0.232f), py(0.265f), 12, pulse, false);
				draw_orange_callout(c, px(0.320f), py(0.265f), 12, pulse, false);
				c.line(90.f, 114.f, float(px(0.232f) - 12), float(py(0.265f)), 2.f, orange);
				c.text_center(48, 102, fr ? "ARME 1+2" : "GUN 1+2", 1, orange);
				c.text_center(48, 116, fr ? "EPAULES" : "SHLD L/R", 1, white);
				draw_orange_callout(c, px(0.676f), py(0.560f), 11, pulse, false);
				draw_orange_callout(c, px(0.794f), py(0.560f), 11, pulse, false);
				c.line(550.f, 190.f, float(px(0.794f) + 11), float(py(0.560f)), 2.f, orange);
				c.text_center(592, 180, fr ? "2 PIST." : "2 PIST.", 1, orange);
				c.text_center(592, 194, fr ? "HANCHES" : "HIPS L/R", 1, white);
				draw_orange_callout(c, px(0.730f), py(0.435f), 10, pulse, false);
				c.text_center(48, 188, fr ? "MAGS" : "MAGS", 1, cyan);
				c.text_center(48, 202, fr ? "TAILLE" : "WAIST", 1, white);
			}
			if (front_hl)
			{
				draw_orange_callout(c, px(0.730f), py(0.125f), 11, pulse, false);
				c.line(550.f, 82.f, float(px(0.730f) + 11), float(py(0.125f)), 2.f, orange);
				c.text_center(592, 78, "NVG", 1, orange);

				draw_orange_callout(c, px(0.720f), py(0.280f), 11, pulse, false);
				draw_orange_callout(c, px(0.785f), py(0.335f), 11, pulse, false);
				c.line(550.f, 130.f, float(px(0.785f) + 11), float(py(0.335f)), 2.f, orange);
				c.text_center(592, 122, "GRENADES", 1, orange);
				c.text_center(592, 136, "CLM/LSR", 1, white);

				draw_orange_callout(c, px(0.822f), py(0.455f), 12, pulse, false);
				c.line(550.f, 174.f, float(px(0.822f) + 12), float(py(0.455f)), 2.f, orange);
				c.text_center(592, 168, fr ? "BRASSARD" : "WRIST", 1, orange);
				c.text_center(592, 182, "HUD 3D", 1, white);

				draw_orange_callout(c, px(0.730f), py(0.435f), 10, pulse, false);
				c.text_center(48, 178, fr ? "MAGS" : "MAGS", 1, cyan);
				c.text_center(48, 192, fr ? "TAILLE" : "WAIST", 1, white);
			}
		}

		inline void rasterize_panel(std::vector<std::uint32_t>& px, const controller_input::frame& input,
			int step, bool validated, bool done_banner, bool fr, std::uint64_t now_ms) noexcept
		{
			px.assign(std::size_t(panel_w) * panel_h, rgba(10, 16, 22, 226));
			canvas c{px, int(panel_w), int(panel_h)};

			const float pulse = 0.5f + 0.5f * std::sin(float(now_ms) * 0.008f);
			const std::uint32_t cyan = rgba(76, 204, 245, 255);
			const std::uint32_t amber = rgba(255, 198, 52, 255);
			const std::uint32_t green = rgba(86, 255, 142, 255);
			const std::uint32_t white = rgba(235, 245, 252, 255);
			const std::uint32_t dim_txt = rgba(135, 162, 180, 255);

			const std::uint32_t frame_col = done_banner || validated ? green : cyan;
			c.border(0, 0, int(panel_w), int(panel_h), 3, frame_col);
			c.border(6, 6, int(panel_w) - 12, int(panel_h) - 12, 1, rgba(76, 204, 245, 90));

			// Slim header band
			c.fill(8, 8, int(panel_w) - 16, 28, rgba(18, 30, 42, 240));
			const auto fam = active_controller_family(input);
			c.text(18, 15, fr ? "OPTILORD VR" : "OPTILORD VR", 2, cyan);
			// Controller family badge pill
			c.fill(int(panel_w) - 294, 12, 114, 20, rgba(24, 40, 52, 235));
			c.border(int(panel_w) - 294, 12, 114, 20, 1, cyan);
			c.text_center(int(panel_w) - 237, 19, controller_badge_label(fam), 1, white);
			const bool is_frame = (fam == hud_controller::family::steam_frame);
			c.fill(int(panel_w) - 172, 12, 98, 20, rgba(28, 22, 16, 235));
			c.border(int(panel_w) - 172, 12, 98, 20, 1, rgba(255, 140, 26, 220));
			c.text_center(int(panel_w) - 123, 19, is_frame ? "B+UP: SKIP" : "B+Y: SKIP", 1, rgba(255, 168, 72, 255));
			char pbuf[32]{};
			std::snprintf(pbuf, sizeof(pbuf), "%d/%d", std::clamp(step + 1, 1, total_steps), total_steps);
			c.text(int(panel_w) - 62, 15, pbuf, 2, amber);

			// 9-step progress bar
			for (int i = 0; i < total_steps; ++i)
			{
				const int sx = 20 + i * 67;
				const std::uint32_t col = (done_banner || i < step || (i == step && validated))
					? green
					: (i == step ? amber : rgba(38, 54, 68, 255));
				c.fill(sx, 40, 61, 5, col);
			}

			if (done_banner)
			{
				c.text_center(int(panel_w) / 2, 148,
					fr ? "PRET !" : "READY!", 4, green);
				c.text_center(int(panel_w) / 2, 210,
					"VR_TUTORIAL", 2, dim_txt);
				return;
			}

			const auto hl = highlights_for_step(step);
			const int ctrl_slot = (fam == hud_controller::family::pico) ? 1
				: (fam == hud_controller::family::steam_frame ? 2 : 0);
			const auto& ctrl_sp = get_sprite(ctrl_slot);
			const auto& soldier_sp = get_sprite(3);

			if (step == 2 || step == 3)
			{
				if (soldier_sp.valid)
					draw_studio_soldier(c, 96, 49, 448, 252, soldier_sp, step == 2, step == 3, fr, pulse);
				else
					draw_body_zones(c, int(panel_w) / 2, 174, step == 2, step == 3, fr, pulse);
				if (validated)
					c.text_center(int(panel_w) / 2, 276, fr ? "OK!" : "DONE!", 3, green);
			}
			else if (ctrl_sp.valid)
			{
				draw_side_meters(c, false, input, hl, fr, pulse);
				draw_studio_controllers(c, 96, 49, 448, 252, ctrl_sp, fam, step, input, hl, pulse, fr);
				draw_side_meters(c, true, input, hl, fr, pulse);
				if (validated)
					c.text_center(int(panel_w) / 2, 276, fr ? "OK!" : "DONE!", 3, green);
			}
			else
			{
				// Procedural fallback when PNG assets are absent
				draw_controller(c, 190, 174, false, input, hl, pulse, fam);
				draw_controller(c, 450, 174, true, input, hl, pulse, fam);
				if (validated)
					c.text_center(int(panel_w) / 2, 166, fr ? "OK!" : "DONE!", 3, green);
				else
					c.text_center(int(panel_w) / 2, 166, "LIVE", 1, rgba(96, 200, 235, 190));
			}

			// Compact visual button-badge strip (no prose sentences)
			const std::uint32_t orange = rgba(255, 140, 26, 255);
			const std::uint32_t accent = validated ? green : orange;
			c.fill(14, 308, int(panel_w) - 28, 66, rgba(16, 24, 34, 246));
			c.border(14, 308, int(panel_w) - 28, 66, 2, accent);

			const char* title = "";
			const int cx = int(panel_w) / 2;
			switch (step)
			{
			case 0:
				title = fr ? "DEPLACER / TOURNER" : "MOVE / TURN";
				draw_pill(c, cx - 80, 342, 112, 22, fr ? "STICK G" : "L-STICK", accent, white);
				draw_pill(c, cx + 80, 342, 112, 22, fr ? "STICK D" : "R-STICK", accent, white);
				break;
			case 1:
				title = fr ? "SAISIR / 2E MAIN" : "GRAB / FOREGRIP";
				draw_pill(c, cx - 64, 342, 86, 22, "LG", accent, white);
				draw_pill(c, cx + 64, 342, 86, 22, "RG", accent, white);
				break;
			case 2:
				title = fr ? "HOLSTERS & 2 PISTOLETS" : "HOLSTERS & 2 PISTOLS";
				draw_pill(c, cx - 104, 342, 140, 22, fr ? "EPAULES: ARME 1/2" : "SHLD: GUN 1/2", accent, white);
				draw_pill(c, cx + 104, 342, 140, 22, fr ? "HANCHES: 2 PIST." : "HIPS: 2 PISTOLS", cyan, white);
				break;
			case 3:
				title = fr ? "GILET & BRASSARD 3D" : "VEST & 3D WRIST HUD";
				draw_pill(c, cx - 160, 342, 84, 22, "NVG", cyan, white);
				draw_pill(c, cx - 56, 342, 92, 22, "GRENADES", accent, white);
				draw_pill(c, cx + 56, 342, 96, 22, "CLM / LSR", accent, white);
				draw_pill(c, cx + 168, 342, 92, 22, "HUD 3D", green, white);
				break;
			case 4:
				title = fr ? "TIR / M203" : "FIRE / M203";
				draw_pill(c, cx - 84, 342, 86, 22, "RT: TIR", accent, white);
				draw_pill(c, cx + 70, 342, 142, 22, "GRIP + LT: M203", cyan, white);
				break;
			case 5:
				title = fr ? "MODE DE TIR" : "FIRE SELECTOR";
				draw_pill(c, cx - 72, 342, 96, 22, "2X A / X", accent, white);
				draw_arrow_right(c, cx - 14, cx + 14, 353, accent);
				draw_pill(c, cx + 96, 342, 134, 22, "AUTO / 3RD / SEMI", white, orange);
				break;
			case 6:
				title = fr ? "RECHARGER" : "RELOAD";
				draw_pill(c, cx - 150, 342, 90, 22, "B / Y", accent, white);
				draw_arrow_right(c, cx - 98, cx - 72, 353, accent);
				draw_pill(c, cx - 10, 342, 108, 22, fr ? "GRIP TAILLE" : "WAIST GRIP", accent, white);
				draw_arrow_right(c, cx + 52, cx + 78, 353, accent);
				draw_pill(c, cx + 138, 342, 104, 22, fr ? "CULASSE" : "RACK SLIDE", green, white);
				break;
			case 7:
				title = fr ? "SAUT / SPRINT / BAS" : "JUMP / SPRINT / CROUCH";
				draw_pill(c, cx - 140, 342, 92, 22, fr ? "A: SAUT" : "A: JUMP", accent, white);
				draw_pill(c, cx, 342, 130, 22, fr ? "STICK G: SPRINT" : "L-CLICK: SPRINT", accent, white);
				draw_pill(c, cx + 146, 342, 118, 22, fr ? "D BAS: ACCR." : "R-DN: CROUCH", cyan, white);
				break;
			case 8:
				title = fr ? "MENU / RECENTRER" : "MENU / RECENTER";
				draw_pill(c, cx - 78, 342, 112, 22, "X: MENU", accent, white);
				draw_pill(c, cx + 78, 342, 124, 22, fr ? "HOLD: CENTRER" : "HOLD: RECENTER", cyan, white);
				break;
			default:
				break;
			}
			c.text_center(cx, 318, title, 2, accent);
		}

		inline void rasterize_hint(std::vector<std::uint32_t>& px, hint_kind kind, bool fr,
			std::uint64_t now_ms, hud_controller::family fam) noexcept
		{
			px.assign(std::size_t(hint_w) * hint_h, rgba(10, 16, 22, 232));
			canvas c{px, int(hint_w), int(hint_h)};
			const float pulse = 0.5f + 0.5f * std::sin(float(now_ms) * 0.010f);
			const unsigned pa = unsigned(185.f + 70.f * pulse);
			const std::uint32_t orange = rgba(255, 140, 26, pa);
			const std::uint32_t cyan = rgba(76, 204, 245, pa);
			const std::uint32_t green = rgba(96, 255, 148, pa);
			const std::uint32_t accent = (kind == hint_kind::holster || kind == hint_kind::grenade_launcher)
				? cyan : (kind == hint_kind::air_support ? green : orange);
			const std::uint32_t white = rgba(240, 248, 255, 255);

			c.border(0, 0, int(hint_w), int(hint_h), 3, accent);

			const int vx = 10, vy = 10, vw = 320, vh = 180;
			const auto px_at = [&](float u) noexcept { return vx + int(std::lround(u * float(vw))); };
			const auto py_at = [&](float v) noexcept { return vy + int(std::lround(v * float(vh))); };

			if (kind == hint_kind::fire_mode)
			{
				const int mode_id = weapons::fire_selector::current_label_id();
				const int bars = (mode_id == 1) ? 4 : (mode_id == 2 ? 3 : 1);
				const char* lbl = (mode_id == 1) ? "AUTO" : (mode_id == 2 ? "3-RD" : "SEMI");
				const std::uint32_t mcol = (mode_id == 1) ? orange : (mode_id == 2 ? cyan : green);
				c.border(0, 0, int(hint_w), int(hint_h), 4, mcol);
				c.fill(16, 16, 260, 168, rgba(16, 24, 34, 245));
				c.border(16, 16, 260, 168, 2, rgba(80, 118, 144, 220));
				const int total_w = bars * 36 + (bars - 1) * 18;
				const int start_x = 16 + (260 - total_w) / 2;
				for (int i = 0; i < bars; ++i)
				{
					const int bx = start_x + i * 54;
					c.fill(bx, 48, 36, 108, mcol);
					c.fill(bx + 6, 36, 24, 16, rgba(255, 224, 140, 245));
					c.border(bx, 48, 36, 108, 2, white);
				}
				draw_pill(c, 396, 62, 184, 76, lbl, mcol, white, 4, rgba(20, 30, 42, 248));
				return;
			}

			if (kind == hint_kind::holster)
			{
				const auto& sp = get_sprite(3);
				if (sp.valid)
				{
					blit_sprite(c, sp, vx, vy, vw, vh);
					c.border(vx, vy, vw, vh, 2, rgba(76, 140, 172, 220));
					draw_orange_callout(c, px_at(0.232f), py_at(0.265f), 11, pulse, false);
					draw_orange_callout(c, px_at(0.320f), py_at(0.265f), 11, pulse, false);
					draw_orange_callout(c, px_at(0.676f), py_at(0.560f), 10, pulse, false);
					draw_orange_callout(c, px_at(0.794f), py_at(0.560f), 10, pulse, false);
				}
				else
				{
					c.fill(vx, vy, vw, vh, rgba(18, 28, 38, 240));
					c.border(vx, vy, vw, vh, 2, accent);
					draw_body_zones(c, vx + vw / 2, vy + vh / 2, true, false, fr, pulse);
				}
				draw_pill(c, 422, 34, 134, 28, "LG / RG", orange, white, 2);
				draw_arrow_down(c, 422, 68, 92, orange);
				draw_pill(c, 422, 98, 144, 26, fr ? "EPAULE / HANCHE" : "SHLD / HIP", cyan, white, 1);
				draw_pill(c, 422, 148, 148, 32, "HOLSTERS", accent, white, 2, rgba(20, 38, 48, 248));
				return;
			}

			const int ctrl_slot = (fam == hud_controller::family::pico) ? 1
				: (fam == hud_controller::family::steam_frame ? 2 : 0);
			const auto& sp = get_sprite(ctrl_slot);
			const auto uv = uv_for_family(fam);
			const auto pt = [&](const float p[2]) noexcept -> std::pair<int, int>
			{
				return {px_at(p[0]), py_at(p[1])};
			};

			if (sp.valid)
			{
				blit_sprite(c, sp, vx, vy, vw, vh);
				c.border(vx, vy, vw, vh, 2, rgba(76, 140, 172, 220));
			}
			else
			{
				c.fill(vx, vy, vw, vh, rgba(18, 28, 38, 240));
				c.border(vx, vy, vw, vh, 2, accent);
			}

			if (kind == hint_kind::pickup_left || kind == hint_kind::pickup_right || kind == hint_kind::pickup_both)
			{
				const float blink = (std::sin(float(now_ms) * 0.014f) > -0.25f) ? 1.f : 0.30f;
				if (sp.valid)
				{
					if (kind == hint_kind::pickup_left || kind == hint_kind::pickup_both)
					{
						auto [lx, ly] = pt(uv.l_grip);
						draw_orange_callout(c, lx, ly, 18, blink, false);
					}
					if (kind == hint_kind::pickup_right || kind == hint_kind::pickup_both)
					{
						auto [rx, ry] = pt(uv.r_grip);
						draw_orange_callout(c, rx, ry, 18, blink, false);
					}
				}
				// Right panel: mini inner-grip trigger diagram + localized hand & action pills
				const int bx = 342, by = 14, bw = 160, bh = 88;
				c.fill(bx, by, bw, bh, rgba(16, 24, 34, 242));
				c.border(bx, by, bw, bh, 2, rgba(84, 128, 156, 220));
				// Controller handle silhouette (side profile showing inner grip paddle)
				const bool flip = (kind == hint_kind::pickup_left);
				const int hx = flip ? (bx + 88) : (bx + 54);
				const int hy = by + 18;
				c.fill(hx, hy, 22, 54, rgba(58, 72, 88, 245));
				c.fill(hx - 6, hy - 4, 34, 16, rgba(72, 88, 106, 245));
				c.border(hx, hy, 22, 54, 1, rgba(130, 152, 174, 230));
				// Blinking orange inner-grip paddle on the side facing inward
				const std::uint32_t grip_col = rgba(255, 140, 26, unsigned(150.f + 105.f * blink));
				const int gx = flip ? (hx - 10) : (hx + 22);
				c.fill(gx, hy + 16, 10, 26, grip_col);
				c.border(gx, hy + 16, 10, 26, 1, white);
				// Inward squeeze arrow pointing to the inner grip paddle
				const int ax0 = flip ? (gx - 30) : (gx + 40);
				const int ax1 = flip ? (gx - 6) : (gx + 16);
				const int ay = hy + 29;
				c.fill(std::min(ax0, ax1), ay - 2, std::abs(ax1 - ax0), 4, grip_col);
				if (flip) { c.fill(ax1 - 6, ay - 6, 6, 12, grip_col); }
				else      { c.fill(ax1, ay - 6, 6, 12, grip_col); }
				const char* hand_lbl = fr
					? (kind == hint_kind::pickup_left ? "MAIN GAUCHE" : (kind == hint_kind::pickup_right ? "MAIN DROITE" : "GAUCHE / DROITE"))
					: (kind == hint_kind::pickup_left ? "LEFT HAND" : (kind == hint_kind::pickup_right ? "RIGHT HAND" : "LEFT / RIGHT"));
				const char* grip_lbl = fr ? "GACHETTE INT." : "INNER GRIP";
				draw_pill(c, 422, 110, 160, 32, hand_lbl, cyan, white, 2, rgba(16, 36, 48, 248));
				draw_pill(c, 422, 150, 160, 36, grip_lbl, orange, white, 2, rgba(48, 26, 12, 248));
				return;
			}

			if (kind == hint_kind::action_prompt)
			{
				const auto vp = hud_prompts::latest_visual_prompt();
				const float blink = (std::sin(float(now_ms) * 0.014f) > -0.25f) ? 1.f : 0.25f;
				const bool is_trig = (vp.operation == hud_prompts::control::trigger ||
					vp.message == hud_prompts::key::trainer_fire || vp.message == hud_prompts::key::c4_detonate);
				const bool is_rstick = (vp.operation == hud_prompts::control::right_stick_down ||
					vp.message == hud_prompts::key::trainer_crouch || vp.message == hud_prompts::key::trainer_prone);
				const bool is_reload = (vp.message == hud_prompts::key::trainer_reload || vp.message == hud_prompts::key::m203_reload);
				const bool is_jump = (vp.message == hud_prompts::key::trainer_jump);
				const bool is_sprint = (vp.message == hud_prompts::key::trainer_sprint);
				const bool is_menu = (vp.message == hud_prompts::key::trainer_menu);
				if (is_reload)
				{
					if (sp.valid)
					{
						auto [bx, by] = pt(uv.btn_b); draw_orange_callout(c, bx, by, 12, blink, false);
						auto [yx, yy] = pt(uv.btn_y); draw_orange_callout(c, yx, yy, 12, blink, false);
						auto [lx, ly] = pt(uv.l_grip); draw_orange_callout(c, lx, ly, 14, blink, false);
						auto [rx, ry] = pt(uv.r_grip); draw_orange_callout(c, rx, ry, 14, blink, false);
					}
					draw_pill(c, 422, 34, 144, 42, "B / Y", orange, white, 2, rgba(46, 26, 12, 248));
					draw_arrow_down(c, 422, 82, 108, orange);
					draw_pill(c, 422, 114, 144, 48, "GRIP", orange, white, 2, rgba(46, 26, 12, 248));
				}
				else if (is_trig)
				{
					if (sp.valid)
					{
						auto [lx, ly] = pt(uv.l_trig); draw_orange_callout(c, lx, ly, 15, blink, false);
						auto [rx, ry] = pt(uv.r_trig); draw_orange_callout(c, rx, ry, 15, blink, false);
					}
					draw_arrow_down(c, 422, 34, 74, orange);
					draw_pill(c, 422, 86, 152, 56, vp.message == hud_prompts::key::c4_detonate ? "RT" : "RT / LT", orange, white, 2, rgba(46, 26, 12, 248));
				}
				else if (is_rstick)
				{
					if (sp.valid)
					{
						auto [rx, ry] = pt(uv.r_stick); draw_orange_callout(c, rx, ry, 16, blink, false);
					}
					draw_pill(c, 422, 42, 152, 48, fr ? "STICK D" : "R-STICK", orange, white, 2, rgba(46, 26, 12, 248));
					draw_arrow_down(c, 422, 98, 146, orange);
				}
				else if (is_jump)
				{
					if (sp.valid)
					{
						auto [ax, ay] = pt(uv.btn_a); draw_orange_callout(c, ax, ay, 15, blink, false);
					}
					draw_pill(c, 422, 74, 144, 56, "A", orange, white, 3, rgba(46, 26, 12, 248));
				}
				else if (is_sprint)
				{
					if (sp.valid)
					{
						auto [lx, ly] = pt(uv.l_stick); draw_orange_callout(c, lx, ly, 16, blink, false);
					}
					draw_pill(c, 422, 74, 152, 56, fr ? "STICK G" : "L-STICK", orange, white, 2, rgba(46, 26, 12, 248));
				}
				else if (is_menu)
				{
					if (sp.valid)
					{
						auto [xx, xy] = pt(uv.btn_x); draw_orange_callout(c, xx, xy, 15, blink, false);
					}
					draw_pill(c, 422, 74, 144, 56, "X", orange, white, 3, rgba(46, 26, 12, 248));
				}
				else
				{
					if (sp.valid)
					{
						auto [lx, ly] = pt(uv.l_grip); draw_orange_callout(c, lx, ly, 16, blink, false);
						auto [rx, ry] = pt(uv.r_grip); draw_orange_callout(c, rx, ry, 16, blink, false);
					}
					draw_arrow_down(c, 422, 34, 74, orange);
					draw_pill(c, 422, 86, 152, 56, "GRIP", orange, white, 3, rgba(46, 26, 12, 248));
				}
				return;
			}

			if (kind == hint_kind::air_support)
			{
				if (sp.valid)
				{
					auto [lx, ly] = pt(uv.l_grip); draw_orange_callout(c, lx, ly, 12, pulse, false);
					auto [rx, ry] = pt(uv.r_grip); draw_orange_callout(c, rx, ry, 12, pulse, false);
					auto [tx, ty] = pt(uv.r_trig); draw_orange_callout(c, tx, ty, 12, pulse, false);
				}
				draw_pill(c, 422, 28, 134, 28, "GRIP", orange, white, 2);
				draw_arrow_down(c, 422, 62, 86, orange);
				draw_pill(c, 422, 92, 134, 28, "RT", green, white, 2);
				draw_pill(c, 422, 148, 148, 32, "LASER AIR", green, white, 2, rgba(16, 40, 26, 248));
			}
			else if (kind == hint_kind::grenade_launcher_reload)
			{
				if (sp.valid)
				{
					auto [lx, ly] = pt(uv.l_grip); draw_orange_callout(c, lx, ly, 13, pulse, false);
					auto [rx, ry] = pt(uv.r_grip); draw_orange_callout(c, rx, ry, 13, pulse, false);
					draw_arrow_down(c, vx + vw / 2, vy + 74, vy + 108 + int(std::lround(6.f * pulse)), orange);
				}
				draw_pill(c, 422, 28, 134, 28, "GRIP", orange, white, 2);
				draw_arrow_down(c, 422, 62, 86, orange);
				draw_pill(c, 422, 92, 140, 28, fr ? "OBUS > TUBE" : "ROUND > TUBE", cyan, white, 1);
				draw_pill(c, 422, 148, 148, 32, fr ? "RECH. M203" : "RELOAD GL", accent, white, 2, rgba(44, 28, 14, 248));
			}
			else if (kind == hint_kind::grenade_launcher)
			{
				if (sp.valid)
				{
					auto [gx, gy] = pt(uv.l_grip); draw_orange_callout(c, gx, gy, 13, pulse, false);
					auto [tx, ty] = pt(uv.l_trig); draw_orange_callout(c, tx, ty, 13, pulse, false);
				}
				draw_pill(c, 422, 28, 134, 28, "GRIP + LT", orange, white, 1);
				draw_arrow_down(c, 422, 62, 86, cyan);
				draw_pill(c, 422, 92, 134, 28, "M203 / GP-25", cyan, white, 1);
				draw_pill(c, 422, 148, 148, 32, fr ? "LANCE-GREN." : "LAUNCHER", cyan, white, 2, rgba(16, 36, 48, 248));
			}
			else
			{
				// Reload hint: studio controller with pulsing orange callouts on B/Y + grips
				if (sp.valid)
				{
					auto [bx, by] = pt(uv.btn_b); draw_orange_callout(c, bx, by, 10, pulse, false);
					auto [yx, yy] = pt(uv.btn_y); draw_orange_callout(c, yx, yy, 10, pulse, false);
					auto [lx, ly] = pt(uv.l_grip); draw_orange_callout(c, lx, ly, 12, pulse, false);
					auto [rx, ry] = pt(uv.r_grip); draw_orange_callout(c, rx, ry, 12, pulse, false);
					draw_arrow_down(c, vx + vw / 2, vy + 74, vy + 108 + int(std::lround(6.f * pulse)), orange);
				}
				draw_pill(c, 422, 18, 126, 26, "B / Y", orange, white, 2);
				draw_arrow_down(c, 422, 47, 63, orange);
				draw_pill(c, 422, 66, 126, 26, "GRIP", orange, white, 2);
				draw_arrow_down(c, 422, 95, 111, green);
				draw_pill(c, 422, 114, 134, 24, fr ? "CULASSE" : "SLIDE", green, white, 1);
				draw_pill(c, 422, 152, 148, 32, fr ? "RECHARGER" : "RELOAD", orange, white, 2, rgba(46, 26, 12, 248));
			}
		}

		inline bool ensure_gpu(ID3D11Device* device) noexcept
		{
			if (gpu.device.Get() == device) return gpu.ready;
			gpu = {};
			gpu.device = device;

			Microsoft::WRL::ComPtr<ID3DBlob> vs_blob, ps_blob, err_blob;
			if (FAILED(D3DCompile(quad_shader, sizeof(quad_shader) - 1, "visual-tutorial", nullptr, nullptr, "vs", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vs_blob, &err_blob)) ||
				FAILED(D3DCompile(quad_shader, sizeof(quad_shader) - 1, "visual-tutorial", nullptr, nullptr, "ps", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps_blob, &err_blob)) ||
				FAILED(device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &gpu.vs)) ||
				FAILED(device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &gpu.ps)) ||
				FAILED(device->CreateDeferredContext(0, &gpu.deferred)))
				return false;

			D3D11_BUFFER_DESC cbd{};
			cbd.ByteWidth = 5 * 16;
			cbd.Usage = D3D11_USAGE_DYNAMIC;
			cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

			D3D11_SAMPLER_DESC samp{};
			samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
			samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
			samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			samp.MaxLOD = D3D11_FLOAT32_MAX;

			D3D11_RASTERIZER_DESC rast{};
			rast.FillMode = D3D11_FILL_SOLID;
			rast.CullMode = D3D11_CULL_NONE;
			rast.DepthClipEnable = TRUE;

			D3D11_DEPTH_STENCIL_DESC ds_off{};
			ds_off.DepthEnable = FALSE;
			ds_off.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;

			D3D11_BLEND_DESC blend{};
			auto& rt = blend.RenderTarget[0];
			rt.BlendEnable = TRUE;
			rt.SrcBlend = D3D11_BLEND_SRC_ALPHA;
			rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
			rt.BlendOp = D3D11_BLEND_OP_ADD;
			rt.SrcBlendAlpha = D3D11_BLEND_ONE;
			rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
			rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
			rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

			auto make_tex = [&](unsigned w, unsigned h, Microsoft::WRL::ComPtr<ID3D11Texture2D>& tex,
				Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& srv) -> bool
			{
				D3D11_TEXTURE2D_DESC td{};
				td.Width = w;
				td.Height = h;
				td.MipLevels = 1;
				td.ArraySize = 1;
				td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				td.SampleDesc = {1, 0};
				td.Usage = D3D11_USAGE_DYNAMIC;
				td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
				return SUCCEEDED(device->CreateTexture2D(&td, nullptr, &tex)) &&
					SUCCEEDED(device->CreateShaderResourceView(tex.Get(), nullptr, &srv));
			};

			gpu.ready =
				SUCCEEDED(device->CreateBuffer(&cbd, nullptr, &gpu.cb)) &&
				SUCCEEDED(device->CreateSamplerState(&samp, &gpu.sampler)) &&
				SUCCEEDED(device->CreateRasterizerState(&rast, &gpu.raster)) &&
				SUCCEEDED(device->CreateDepthStencilState(&ds_off, &gpu.depth_off)) &&
				SUCCEEDED(device->CreateBlendState(&blend, &gpu.blend)) &&
				make_tex(panel_w, panel_h, gpu.panel_tex, gpu.panel_srv) &&
				make_tex(hint_w, hint_h, gpu.hint_tex, gpu.hint_srv) &&
				make_tex(hint_w, hint_h, gpu.pickup_tex, gpu.pickup_srv) &&
				make_tex(hint_w, hint_h, gpu.mode_tex, gpu.mode_srv) &&
				make_tex(hint_w, hint_h, gpu.action_tex, gpu.action_srv);
			return gpu.ready;
		}

		inline bool upload_tex(ID3D11DeviceContext* context, ID3D11Texture2D* tex,
			const std::vector<std::uint32_t>& px, unsigned w, unsigned h) noexcept
		{
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(context->Map(tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
			const auto row_bytes = w * 4;
			for (unsigned y = 0; y < h; ++y)
				std::memcpy(static_cast<std::byte*>(mapped.pData) + y * mapped.RowPitch,
					px.data() + std::size_t(y) * w, row_bytes);
			context->Unmap(tex, 0);
			return true;
		}

		inline bool draw_quad(ID3D11DeviceContext* context, ID3D11RenderTargetView* target,
			ID3D11ShaderResourceView* srv, unsigned width, unsigned height,
			const std::array<float, 3>& center, const std::array<float, 3>& right,
			const std::array<float, 3>& up, float half_w, float half_h,
			const std::array<float, 3>& eye_origin, const std::array<float, 16>& vp,
			float alpha = 1.f) noexcept
		{
			struct cb_data { float corners[4][4]; float tint[4]; };
			cb_data cb{};
			for (int i = 0; i < 4; ++i)
			{
				const float sx = (i & 1) ? half_w : -half_w;
				const float sy = (i & 2) ? -half_h : half_h;
				const float rx = (center[0] + right[0] * sx + up[0] * sy) - eye_origin[0];
				const float ry = (center[1] + right[1] * sx + up[1] * sy) - eye_origin[1];
				const float rz = (center[2] + right[2] * sx + up[2] * sy) - eye_origin[2];
				for (int c = 0; c < 4; ++c)
				{
					const float v = rx * vp[c] + ry * vp[4 + c] + rz * vp[8 + c] + vp[12 + c];
					if (!std::isfinite(v)) return false;
					cb.corners[i][c] = v;
				}
			}
			bool any_front = false;
			for (int i = 0; i < 4; ++i)
				if (cb.corners[i][3] >= 0.01f) any_front = true;
			if (!any_front) return false;
			cb.tint[0] = cb.tint[1] = cb.tint[2] = 1.f;
			cb.tint[3] = alpha;

			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(gpu.deferred->Map(gpu.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
			std::memcpy(mapped.pData, &cb, sizeof(cb));
			gpu.deferred->Unmap(gpu.cb.Get(), 0);

			D3D11_VIEWPORT viewport{0.f, 0.f, float(width), float(height), 0.f, 1.f};
			gpu.deferred->RSSetViewports(1, &viewport);
			gpu.deferred->RSSetState(gpu.raster.Get());
			gpu.deferred->OMSetRenderTargets(1, &target, nullptr);
			gpu.deferred->OMSetDepthStencilState(gpu.depth_off.Get(), 0);
			gpu.deferred->OMSetBlendState(gpu.blend.Get(), nullptr, UINT_MAX);
			gpu.deferred->IASetInputLayout(nullptr);
			gpu.deferred->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
			auto* cb_ptr = gpu.cb.Get();
			auto* samp_ptr = gpu.sampler.Get();
			gpu.deferred->VSSetShader(gpu.vs.Get(), nullptr, 0);
			gpu.deferred->VSSetConstantBuffers(0, 1, &cb_ptr);
			gpu.deferred->PSSetShader(gpu.ps.Get(), nullptr, 0);
			gpu.deferred->PSSetShaderResources(0, 1, &srv);
			gpu.deferred->PSSetSamplers(0, 1, &samp_ptr);
			gpu.deferred->Draw(4, 0);

			Microsoft::WRL::ComPtr<ID3D11CommandList> commands;
			if (FAILED(gpu.deferred->FinishCommandList(FALSE, &commands))) return false;
			if (!native_conversion_command_list::mark(commands.Get())) return false;
			context->ExecuteCommandList(commands.Get(), TRUE);
			return true;
		}

		inline void mark_done() noexcept
		{
			active.store(false);
			completed_banner.store(false);
			session_dismissed.store(true);
			step_validated.store(false);
			skip_hold_start_ms = 0;
			if (done_dvar)
			{
				done_dvar->current.enabled = true;
				done_dvar->latched.enabled = true;
			}
			const std::lock_guard lock(board_mutex);
			board = {};
		}

		inline void begin_walkthrough() noexcept
		{
			step_idx.store(0);
			step_validated.store(false);
			completed_banner.store(false);
			skip_hold_start_ms = 0;
			active.store(true);
			console::info("[VR Tutorial] Walkthrough started (step 1/%d)\n", total_steps);
			const std::lock_guard lock(board_mutex);
			board = {};
		}

		inline bool step_satisfied(int step, const controller_input::frame& input, int dominant) noexcept
		{
			const int off = 1 - dominant;
			const bool any_grip = (input.squeeze[0].active && input.squeeze[0].down) || (input.squeeze[1].active && input.squeeze[1].down);
			const bool any_trig = (input.trigger[0].active && input.trigger[0].down) || (input.trigger[1].active && input.trigger[1].down);
			const bool any_face = (input.primary[0].active && input.primary[0].down) ||
				(input.primary[1].active && input.primary[1].down) ||
				(input.secondary[0].active && input.secondary[0].down) ||
				(input.secondary[1].active && input.secondary[1].down);
			switch (step)
			{
			case 0: return std::hypot(input.move[0], input.move[1]) > 0.45f || std::abs(input.turn[0]) > 0.45f;
			case 1: return any_grip;
			case 2: return any_grip || any_face;
			case 3: return any_grip || any_trig || any_face;
			case 4: return any_trig;
			case 5: return any_face;
			case 6: return (input.secondary[0].active && input.secondary[0].down) ||
				(input.secondary[1].active && input.secondary[1].down) ||
				(input.squeeze[off].active && input.squeeze[off].down);
			case 7: return (input.jump.active && input.jump.down) ||
				(input.sprint.active && input.sprint.down) ||
				input.turn[1] < -0.55f;
			case 8: return (input.menu_recenter.active && input.menu_recenter.down) ||
				(input.menu_toggle.active && input.menu_toggle.down) ||
				(input.primary[0].active && input.primary[0].down) ||
				(input.primary[1].active && input.primary[1].down);
			default: return false;
			}
		}

		inline void tick() noexcept
		{
			if (!alive.load()) return;
			const auto* map_dvar = game::Dvar_FindVar("mapname");
			const std::string cur_map = (map_dvar && map_dvar->current.string) ? map_dvar->current.string : "";
			const auto* paused = game::Dvar_FindVar("cl_paused");
			const bool playing = game::CL_IsCgameInitialized() && game::g_entities[0].client &&
				(!paused || paused->current.integer == 0);
			in_gameplay.store(playing);
			const bool master_on = !enabled_dvar || enabled_dvar->current.enabled;
			if (!master_on)
			{
				active.store(false);
				current_hint.store(hint_kind::none);
				return;
			}

			if (!playing)
			{
				current_hint.store(hint_kind::none);
				return;
			}

			const auto now_ms = GetTickCount64();

			// Reset per-map auto-trigger and one-shot hints on map transition
			if (cur_map != last_map)
			{
				last_map = cur_map;
				map_entered_ms = now_ms;
				empty_hands_since_ms = 0;
				active_hint_until_ms = 0;
				holster_hint_shown = false;
				air_hint_shown = false;
				gl_hint_shown = false;
				current_hint.store(hint_kind::none);
				if (cur_map == training_map_name && !session_dismissed.load())
					begin_walkthrough();
			}
			if (!first_launch_checked)
			{
				first_launch_checked = true;
				if (done_dvar && !done_dvar->current.enabled && !session_dismissed.load())
					begin_walkthrough();
			}

			const auto input = controller_input::latest();
			const int dominant = int(handedness::dominant());

			if (active.load())
			{
				current_hint.store(hint_kind::none);
				// Hold B + Y for 800 ms to skip
				if (input.secondary[0].active && input.secondary[0].down &&
					input.secondary[1].active && input.secondary[1].down)
				{
					if (skip_hold_start_ms == 0) skip_hold_start_ms = now_ms;
					else if (now_ms - skip_hold_start_ms >= 800)
					{
						mark_done();
						return;
					}
				}
				else
				{
					skip_hold_start_ms = 0;
				}

				if (completed_banner.load())
				{
					if (now_ms >= banner_end_ms)
						mark_done();
					return;
				}

				if (step_validated.load())
				{
					if (now_ms - step_validated_ms >= 700)
					{
						const int next = step_idx.load() + 1;
						step_validated.store(false);
						if (next >= total_steps)
						{
							completed_banner.store(true);
							banner_end_ms = now_ms + 1500;
						}
						else
						{
							step_idx.store(next);
						}
					}
				}
				else if (input.focused && step_satisfied(step_idx.load(), input, dominant))
				{
					step_validated.store(true);
					step_validated_ms = now_ms;
				}
				return;
			}

			// Discreet contextual in-level hand hints
			if (hints_dvar && !hints_dvar->current.enabled)
			{
				current_hint.store(hint_kind::none);
				return;
			}
			const auto* ps = game::g_entities[0].client;
			const auto ammo = weapons::native_ammunition::observe(ps);
			if (ammo.valid && ammo.weapon != 0 && ammo.loaded == 0 && ammo.reserve > 0)
			{
				empty_hands_since_ms = 0;
				current_hint.store(hint_kind::reload);
				return;
			}

			const auto cur = current_hint.load();
			if ((cur == hint_kind::air_support || cur == hint_kind::holster || cur == hint_kind::grenade_launcher) &&
				now_ms < active_hint_until_ms)
				return;

			if (weapons::underbarrel::enabled())
			{
				for (const auto& item : weapons::carry::held_instances())
				{
					const auto mod = weapons::underbarrel::current(item.id);
					if (mod.active && !mod.fault &&
						(mod.ammo.id.type == weapons::underbarrel::kind::m203 ||
						 mod.ammo.id.type == weapons::underbarrel::kind::gp25))
					{
						if (!mod.ammo.chamber && mod.ammo.reserve > 0 &&
							(mod.owns_support || mod.grip != weapons::underbarrel::lease::none))
						{
							current_hint.store(hint_kind::grenade_launcher_reload);
							return;
						}
						if (!gl_hint_shown)
						{
							gl_hint_shown = true;
							active_hint_until_ms = now_ms + 6000;
							current_hint.store(hint_kind::grenade_launcher);
							return;
						}
					}
				}
			}

			if (cur_map == "village_assault" && !air_hint_shown && now_ms - map_entered_ms >= 2000)
			{
				air_hint_shown = true;
				active_hint_until_ms = now_ms + 6000;
				current_hint.store(hint_kind::air_support);
				return;
			}

			const bool empty_hands = !ammo.valid || ammo.weapon == 0;
			if (empty_hands && !holster_hint_shown)
			{
				if (empty_hands_since_ms == 0) empty_hands_since_ms = now_ms;
				else if (now_ms - empty_hands_since_ms >= 1500)
				{
					holster_hint_shown = true;
					active_hint_until_ms = now_ms + 5000;
					current_hint.store(hint_kind::holster);
					return;
				}
			}
			else
			{
				empty_hands_since_ms = 0;
			}

			current_hint.store(hint_kind::none);
		}

		inline void compose(const eye_composition::event& event, ID3D11DeviceContext* context,
			ID3D11ShaderResourceView*, ID3D11RenderTargetView* target) noexcept
		{
			if (!alive.load() || !context || !target || event.eye >= 2 ||
				!event.width || !event.height || event.width > 16384 || event.height > 16384 ||
				context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
				return;
			const bool tut_enabled = !enabled_dvar || enabled_dvar->current.enabled;
			const bool show_panel = tut_enabled && active.load();
			const auto hk = current_hint.load();
			const bool show_hint = tut_enabled && !show_panel && hk != hint_kind::none && in_gameplay.load() &&
				(!hints_dvar || hints_dvar->current.enabled);
			const bool playing_now = in_gameplay.load();
			const auto now_ms = GetTickCount64();
			const auto switched_ms = weapons::fire_selector::last_switched_ms();
			const int mode_id = weapons::fire_selector::current_label_id();
			const bool show_fire_mode = playing_now && switched_ms != 0 && now_ms >= switched_ms &&
				(now_ms - switched_ms) <= 2200 && mode_id > 0;
			const auto world_view = playing_now ? interaction::latest() : interaction::presentation{};
			const auto input = controller_input::latest();
			const bool fresh_pickup = tut_enabled && playing_now && (world_view.targets[0] || world_view.targets[1]) &&
				world_view.at.time_since_epoch().count() != 0 &&
				controller_input::clock::now() >= world_view.at &&
				(controller_input::clock::now() - world_view.at) <= std::chrono::milliseconds(150);
			const auto vp_prompt = playing_now ? hud_prompts::latest_visual_prompt() : hud_prompts::active_visual_prompt{};
			const bool show_action = tut_enabled && playing_now && !show_panel && !fresh_pickup &&
				(!hints_dvar || hints_dvar->current.enabled) &&
				vp_prompt.timestamp_ms != 0 && now_ms >= vp_prompt.timestamp_ms &&
				(now_ms - vp_prompt.timestamp_ms) <= 650 && vp_prompt.message != hud_prompts::key::count;
			if (!show_panel && !show_hint && !show_fire_mode && !fresh_pickup && !show_action) return;

			head_pose_bridge::spatial_frame frame{};
			if (!input.focused || !head_pose_bridge::get_spatial_frame(frame) || frame.generation != input.reference_generation) return;
			const float u = frame.units_per_meter;
			if (!std::isfinite(u) || u <= 0.f || !event.model_origins.valid) return;

			std::array<float, 16> vp{};
			std::memcpy(vp.data(), event.views.eyes[event.eye].bytes.data() + engine_stereo_view::h2_current_view_projection_offset, sizeof(vp));
			for (const float f : vp)
				if (!std::isfinite(f)) return;

			Microsoft::WRL::ComPtr<ID3D11Device> device, owner;
			context->GetDevice(&device);
			target->GetDevice(&owner);
			if (!device || owner.Get() != device.Get() || !ensure_gpu(device.Get())) return;

			const bool fr = game_text::current() == game_text::locale::french;
			const auto& eye_origin = event.model_origins.eyes[event.eye];
			const auto fam = active_controller_family(input);

			const auto draw_billboard = [&](ID3D11ShaderResourceView* srv, const std::array<float, 3>& center,
				float half_w, float half_h, float max_dist_m, float alpha) noexcept
			{
				const float dx = frame.head_position[0] - center[0];
				const float dy = frame.head_position[1] - center[1];
				const float dz = frame.head_position[2] - center[2];
				const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
				if (!std::isfinite(len) || len < 0.05f * u || len > max_dist_m * u) return;
				const std::array<float, 3> fwd{dx / len, dy / len, dz / len};
				const float hlen = std::hypot(fwd[0], fwd[1]);
				if (hlen < 0.01f) return;
				const std::array<float, 3> right{fwd[1] / hlen, -fwd[0] / hlen, 0.f};
				const std::array<float, 3> up{
					-fwd[2] * right[1],
					fwd[2] * right[0],
					right[0] * fwd[1] - right[1] * fwd[0]
				};
				(void)draw_quad(context, target, srv, event.width, event.height,
					center, right, up, half_w, half_h, eye_origin, vp, alpha);
			};

			if (show_panel)
			{
				const float head_yaw = std::atan2(frame.head_yaw_axis[0][1], frame.head_yaw_axis[0][0]);
				board_pose bp{};
				{
					const std::lock_guard lock(board_mutex);
					float delta = head_yaw - board.yaw_rad;
					while (delta > 3.14159265f) delta -= 6.2831853f;
					while (delta < -3.14159265f) delta += 6.2831853f;
					if (!board.valid || board.reference_generation != frame.generation || std::abs(delta) > 0.66f)
					{
						board.yaw_rad = head_yaw;
						board.reference_generation = frame.generation;
						board.center = {
							frame.head_position[0] + std::cos(head_yaw) * 1.05f * u,
							frame.head_position[1] + std::sin(head_yaw) * 1.05f * u,
							frame.head_position[2] - 0.14f * u
						};
						board.valid = true;
					}
					bp = board;
				}
				const std::array<float, 3> right{std::sin(bp.yaw_rad), -std::cos(bp.yaw_rad), 0.f};
				const std::array<float, 3> up{0.f, 0.f, 1.f};

				if ((now_ms - gpu.last_panel_ms) >= 33)
				{
					rasterize_panel(gpu.panel_px, input, step_idx.load(), step_validated.load(),
						completed_banner.load(), fr, now_ms);
					if (upload_tex(context, gpu.panel_tex.Get(), gpu.panel_px, panel_w, panel_h))
						gpu.last_panel_ms = now_ms;
				}
				if (gpu.last_panel_ms > 0)
					(void)draw_quad(context, target, gpu.panel_srv.Get(), event.width, event.height,
						bp.center, right, up, 0.39f * u, 0.234f * u, eye_origin, vp, 0.96f);
				return;
			}

			if (show_hint)
			{
				// Contextual hand hint above the off-hand controller
				const int off_hand = 1 - int(handedness::dominant());
				if (input.grip[off_hand].valid)
				{
					head_pose_bridge::world_pose wp{};
					if (head_pose_bridge::tracking_to_world(frame, input.grip[off_hand].tracking, wp))
					{
						const std::array<float, 3> center{wp.position[0], wp.position[1], wp.position[2] + 0.11f * u};
						if ((now_ms - gpu.last_hint_ms) >= 50)
						{
							rasterize_hint(gpu.hint_px, hk, fr, now_ms, fam);
							if (upload_tex(context, gpu.hint_tex.Get(), gpu.hint_px, hint_w, hint_h))
								gpu.last_hint_ms = now_ms;
						}
						if (gpu.last_hint_ms > 0)
							draw_billboard(gpu.hint_srv.Get(), center, 0.13f * u, 0.051f * u, 1.8f, 0.94f);
					}
				}
			}

			if (fresh_pickup && world_view.reference == frame.generation)
			{
				const bool has0 = bool(world_view.targets[0]);
				const bool has1 = bool(world_view.targets[1]);
				const bool same = has0 && has1 && world_view.targets[0].key == world_view.targets[1].key;
				const auto& t = has0 ? world_view.targets[0] : world_view.targets[1];
				const auto pk = same ? hint_kind::pickup_both : (has0 ? hint_kind::pickup_left : hint_kind::pickup_right);
				const std::array<float, 3> center{t.position[0], t.position[1], t.position[2] + 0.26f * u};
				if (pk != gpu.last_pickup_kind || (now_ms - gpu.last_pickup_ms) >= 50)
				{
					rasterize_hint(gpu.pickup_px, pk, fr, now_ms, fam);
					if (upload_tex(context, gpu.pickup_tex.Get(), gpu.pickup_px, hint_w, hint_h))
					{
						gpu.last_pickup_ms = now_ms;
						gpu.last_pickup_kind = pk;
					}
				}
				if (gpu.last_pickup_ms > 0)
					draw_billboard(gpu.pickup_srv.Get(), center, 0.22f * u, 0.086f * u, 4.5f, 0.96f);
			}

			if (show_fire_mode)
			{
				const float head_yaw = std::atan2(frame.head_yaw_axis[0][1], frame.head_yaw_axis[0][0]);
				const std::array<float, 3> center{
					frame.head_position[0] + std::cos(head_yaw) * 0.78f * u,
					frame.head_position[1] + std::sin(head_yaw) * 0.78f * u,
					frame.head_position[2] - 0.13f * u
				};
				if (mode_id != gpu.last_mode_id || (now_ms - gpu.last_mode_ms) >= 50)
				{
					rasterize_hint(gpu.mode_px, hint_kind::fire_mode, fr, now_ms, fam);
					if (upload_tex(context, gpu.mode_tex.Get(), gpu.mode_px, hint_w, hint_h))
					{
						gpu.last_mode_ms = now_ms;
						gpu.last_mode_id = mode_id;
					}
				}
				if (gpu.last_mode_ms > 0)
					draw_billboard(gpu.mode_srv.Get(), center, 0.18f * u, 0.070f * u, 2.5f, 0.96f);
			}

			if (show_action)
			{
				const float head_yaw = std::atan2(frame.head_yaw_axis[0][1], frame.head_yaw_axis[0][0]);
				const std::array<float, 3> center{
					frame.head_position[0] + std::cos(head_yaw) * 0.85f * u,
					frame.head_position[1] + std::sin(head_yaw) * 0.85f * u,
					frame.head_position[2] - 0.24f * u
				};
				if (int(vp_prompt.message) != gpu.last_action_key || (now_ms - gpu.last_action_ms) >= 50)
				{
					rasterize_hint(gpu.action_px, hint_kind::action_prompt, fr, now_ms, fam);
					if (upload_tex(context, gpu.action_tex.Get(), gpu.action_px, hint_w, hint_h))
					{
						gpu.last_action_ms = now_ms;
						gpu.last_action_key = int(vp_prompt.message);
					}
				}
				if (gpu.last_action_ms > 0)
					draw_billboard(gpu.action_srv.Get(), center, 0.19f * u, 0.074f * u, 2.5f, 0.96f);
			}
		}
	}

	inline void start()
	{
		if (detail::alive.exchange(true)) return;
		detail::enabled_dvar = dvars::register_bool("vr_visualTutorial", true, game::DVAR_FLAG_SAVED,
			"Enable interactive 3D VR controller & trigger visual tutorial");
		detail::done_dvar = dvars::register_bool("vr_visualTutorialDone", false, game::DVAR_FLAG_SAVED,
			"Marks the visual VR controller tutorial as completed");
		detail::hints_dvar = dvars::register_bool("vr_visualTutorialHints", true, game::DVAR_FLAG_SAVED,
			"Show discreet contextual VR controller hints near your hands");
		static const char* controller_options[]{"auto", "quest3", "pico", "steam_frame", "index", nullptr};
		detail::controller_dvar = dvars::register_enum("vr_tutorialController", controller_options, 0, game::DVAR_FLAG_SAVED,
			"Controller schematic in VR visual tutorial: auto, quest3, pico, steam_frame, or index");
		command::add("vr_tutorial", []
		{
			detail::session_dismissed.store(false);
			detail::begin_walkthrough();
			console::info("[VR] Visual controller tutorial started (hold B+Y or run vr_tutorial_skip to close)\n");
		});
		command::add("vr_tutorial_skip", []
		{
			detail::mark_done();
			console::info("[VR] Visual controller tutorial skipped\n");
		});
		scheduler::loop(detail::tick, scheduler::pipeline::server, std::chrono::milliseconds(33));
		detail::registration = eye_composition::register_consumer(detail::compose, eye_composition::layer::visual_tutorial);
	}

	inline void stop() noexcept
	{
		detail::alive.store(false);
		detail::registration.reset();
	}
}
