#pragma once
#include "../controller_input.hpp"
#include "../head_pose_bridge.hpp"
#include "../hud_controller.hpp"
#include "../handedness.hpp"
#include "../eye_composition.hpp"
#include "../engine_stereo_view.hpp"
#include "../native_conversion_command_list.hpp"
#include "native_ammunition.hpp"
#include "underbarrel_runtime.hpp"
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
	inline constexpr unsigned hint_w = 224, hint_h = 112;
	inline constexpr int total_steps = 9;
	inline constexpr const char* training_map_name = "killhouse";

	enum class hint_kind : int { none = 0, reload = 1, holster = 2, air_support = 3, grenade_launcher = 4, grenade_launcher_reload = 5 };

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
			std::vector<std::uint32_t> panel_px;
			std::vector<std::uint32_t> hint_px;
			std::uint64_t last_panel_ms{};
			std::uint64_t last_hint_ms{};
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
			const std::array<std::string, 3> paths{
				std::string{"vr_tutorial/"} + fname,
				std::string{"overlord-mwr/vr_tutorial/"} + fname,
				std::string{"h2-mod/vr_tutorial/"} + fname
			};
			bool read_ok = false;
			for (const auto& p : paths)
			{
				if (utils::io::read_file(p, &file) && !file.empty())
				{
					read_ok = true;
					break;
				}
			}
			if (!read_ok) return sp;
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
			const std::uint32_t glow = rgba(255, 140, 26, unsigned(105.f + 135.f * pulse));
			const int outer = r + int(std::lround(4.f * pulse));
			c.ring(x, y, outer, 2, active_now ? green : glow);
			c.ring(x, y, r, 3, active_now ? green : orange);
		}

		inline void draw_side_meters(canvas& c, bool is_right, const controller_input::frame& input,
			const control_highlights& hl, bool fr, float pulse) noexcept
		{
			const int side = is_right ? 1 : 0;
			const int panel_x = is_right ? 512 : 14;
			const int panel_w_s = 114;
			const std::uint32_t orange = rgba(255, 140, 26, 255);
			const std::uint32_t green = rgba(96, 255, 148, 255);
			const std::uint32_t cyan = rgba(76, 204, 245, 255);
			const std::uint32_t outline = rgba(95, 138, 162, 220);
			const std::uint32_t white = rgba(235, 245, 252, 255);
			const std::uint32_t pulse_col = rgba(255, 140, 26, unsigned(130.f + 125.f * pulse));

			c.fill(panel_x, 66, panel_w_s, 198, rgba(14, 22, 30, 232));
			c.border(panel_x, 66, panel_w_s, 198, 2, outline);

			const char* hand_lbl = is_right
				? (fr ? "MAIN DROITE" : "RIGHT HAND")
				: (fr ? "MAIN GAUCHE" : "LEFT HAND");
			c.text_center(panel_x + panel_w_s / 2, 76, hand_lbl, 1, cyan);
			c.fill(panel_x + 8, 90, panel_w_s - 16, 1, rgba(70, 110, 132, 180));

			const float trig_v = analog_or_digital(input.trigger_analog[side], input.trigger[side]);
			const bool trig_hl = is_right ? hl.r_trig : hl.l_trig;
			const int tx = panel_x + 18;
			const int gx = panel_x + 68;
			const int by = 116;
			if (trig_hl) c.border(tx - 3, by - 3, 32, 92, 2, pulse_col);
			c.fill(tx, by, 26, 86, rgba(10, 16, 22, 245));
			c.border(tx, by, 26, 86, 2, trig_v > 0.25f ? green : (trig_hl ? orange : outline));
			const int tfill = int(std::lround(trig_v * 82.f));
			if (tfill > 0) c.fill(tx + 2, by + 84 - tfill, 22, tfill, trig_v > 0.5f ? green : orange);
			c.text_center(tx + 13, by - 14, is_right ? "RT" : "LT", 1, trig_hl ? orange : white);

			const float grip_v = analog_or_digital(input.squeeze_analog[side], input.squeeze[side]);
			const bool grip_hl = is_right ? hl.r_grip : hl.l_grip;
			if (grip_hl) c.border(gx - 3, by - 3, 32, 92, 2, pulse_col);
			c.fill(gx, by, 26, 86, rgba(10, 16, 22, 245));
			c.border(gx, by, 26, 86, 2, grip_v > 0.25f ? green : (grip_hl ? orange : outline));
			const int gfill = int(std::lround(grip_v * 82.f));
			if (gfill > 0) c.fill(gx + 2, by + 84 - gfill, 22, gfill, grip_v > 0.5f ? green : orange);
			c.text_center(gx + 13, by - 14, is_right ? "RG" : "LG", 1, grip_hl ? orange : white);

			const auto& sv = is_right ? input.turn : input.move;
			const bool s_hl = is_right ? hl.r_stick : hl.l_stick;
			const int scx = panel_x + panel_w_s / 2;
			const int scy = 236;
			c.circle(scx, scy, 18, rgba(22, 34, 44, 240));
			c.ring(scx, scy, 18, 2, std::hypot(sv[0], sv[1]) > 0.25f ? green : (s_hl ? orange : outline));
			const int sdx = scx + int(std::lround(std::clamp(sv[0], -1.f, 1.f) * 10.f));
			const int sdy = scy - int(std::lround(std::clamp(sv[1], -1.f, 1.f) * 10.f));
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

			c.text_center(71, 78, fr ? "DOS (ARRIERE)" : "BACK RIG", 1, back_hl ? orange : cyan);
			c.text_center(569, 78, fr ? "FACE (AVANT)" : "FRONT RIG", 1, front_hl ? orange : cyan);

			if (back_hl)
			{
				draw_orange_callout(c, px(0.232f), py(0.265f), 11, pulse, false);
				draw_orange_callout(c, px(0.320f), py(0.265f), 11, pulse, false);
				c.line(128.f, 114.f, float(px(0.232f) - 10), float(py(0.265f)), 2.f, orange);
				c.text_center(71, 102, fr ? "ARME 1 + 2" : "GUN 1 + 2", 1, orange);
				c.text_center(71, 116, fr ? "EPAULES G / D" : "L/R SHOULDERS", 1, white);
				draw_orange_callout(c, px(0.676f), py(0.560f), 10, pulse, false);
				draw_orange_callout(c, px(0.794f), py(0.560f), 10, pulse, false);
				c.line(510.f, 184.f, float(px(0.794f) + 10), float(py(0.560f)), 2.f, orange);
				c.text_center(569, 174, fr ? "2 PISTOLETS" : "2 SIDEARMS", 1, orange);
				c.text_center(569, 188, fr ? "HANCHES G / D" : "L/R HIPS", 1, white);
				draw_orange_callout(c, px(0.730f), py(0.435f), 9, pulse, false);
				c.text_center(71, 188, fr ? "CHARGEURS" : "MAGAZINES", 1, cyan);
				c.text_center(71, 202, fr ? "TAILLE (GRIP)" : "WAIST (GRIP)", 1, white);
			}
			if (front_hl)
			{
				draw_orange_callout(c, px(0.730f), py(0.125f), 10, pulse, false);
				c.line(510.f, 96.f, float(px(0.730f) + 10), float(py(0.125f)), 2.f, orange);
				c.text_center(569, 96, "NVG", 1, orange);

				draw_orange_callout(c, px(0.720f), py(0.280f), 10, pulse, false);
				draw_orange_callout(c, px(0.785f), py(0.335f), 10, pulse, false);
				c.line(510.f, 134.f, float(px(0.785f) + 10), float(py(0.335f)), 2.f, orange);
				c.text_center(569, 126, "GRENADES", 1, orange);
				c.text_center(569, 140, fr ? "CLAYM/LASER" : "CLAYM/LASER", 1, white);

				draw_orange_callout(c, px(0.822f), py(0.455f), 11, pulse, false);
				c.line(510.f, 178.f, float(px(0.822f) + 10), float(py(0.455f)), 2.f, orange);
				c.text_center(569, 172, fr ? "BRASSARD 3D" : "3D WRIST HUD", 1, orange);
				c.text_center(569, 186, "AMMO/OBJ/VIT", 1, white);

				draw_orange_callout(c, px(0.730f), py(0.435f), 9, pulse, false);
				c.text_center(71, 178, fr ? "CHARGEURS" : "MAGAZINES", 1, cyan);
				c.text_center(71, 192, fr ? "TAILLE (GRIP)" : "WAIST (GRIP)", 1, white);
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

			// Subtle header band
			c.fill(8, 8, int(panel_w) - 16, 40, rgba(18, 30, 42, 240));
			const auto fam = active_controller_family(input);
			c.text(20, 19, fr ? "OPTILORD VR // GUIDE MANETTES" : "OPTILORD VR // CONTROLLER GUIDE", 2, cyan);
			// Controller family badge pill
			c.fill(int(panel_w) - 196, 15, 118, 22, rgba(24, 40, 52, 235));
			c.border(int(panel_w) - 196, 15, 118, 22, 1, cyan);
			c.text_center(int(panel_w) - 137, 22, controller_badge_label(fam), 1, white);
			char pbuf[32]{};
			std::snprintf(pbuf, sizeof(pbuf), "%d/%d", std::clamp(step + 1, 1, total_steps), total_steps);
			c.text(int(panel_w) - 66, 19, pbuf, 2, amber);

			// 9-step progress bar
			for (int i = 0; i < total_steps; ++i)
			{
				const int sx = 20 + i * 67;
				const std::uint32_t col = (done_banner || i < step || (i == step && validated))
					? green
					: (i == step ? amber : rgba(38, 54, 68, 255));
				c.fill(sx, 53, 61, 5, col);
			}

			if (done_banner)
			{
				c.text_center(int(panel_w) / 2, 148,
					fr ? "PRET AU COMBAT !" : "READY FOR COMBAT!", 4, green);
				c.text_center(int(panel_w) / 2, 210,
					fr ? "CONSOLE: VR_TUTORIAL POUR REVOIR" : "CONSOLE: VR_TUTORIAL TO REPLAY", 2, dim_txt);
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
					draw_studio_soldier(c, 136, 62, 368, 207, soldier_sp, step == 2, step == 3, fr, pulse);
				else
					draw_body_zones(c, int(panel_w) / 2, 174, step == 2, step == 3, fr, pulse);
				if (validated)
					c.text_center(int(panel_w) / 2, 252, fr ? "VALIDE!" : "DONE!", 2, green);
			}
			else if (ctrl_sp.valid)
			{
				draw_side_meters(c, false, input, hl, fr, pulse);
				draw_studio_controllers(c, 136, 62, 368, 207, ctrl_sp, fam, step, input, hl, pulse, fr);
				draw_side_meters(c, true, input, hl, fr, pulse);
				if (validated)
					c.text_center(int(panel_w) / 2, 252, fr ? "VALIDE!" : "DONE!", 2, green);
			}
			else
			{
				// Procedural fallback when PNG assets are absent
				draw_controller(c, 190, 178, false, input, hl, pulse, fam);
				draw_controller(c, 450, 178, true, input, hl, pulse, fam);
				if (validated)
					c.text_center(int(panel_w) / 2, 166, fr ? "VALIDE!" : "DONE!", 3, green);
				else
					c.text_center(int(panel_w) / 2, 166, "LIVE", 1, rgba(96, 200, 235, 190));
			}

			// Bottom instruction card
			c.fill(14, 278, int(panel_w) - 28, 92, rgba(16, 24, 34, 244));
			c.border(14, 278, int(panel_w) - 28, 92, 2, validated ? green : rgba(255, 140, 26, 200));

			const char* title = "";
			const char* desc = "";
			if (fr)
			{
				switch (step)
				{
				case 0: title = "1. DEPLACER & TOURNER"; desc = "POUSSEZ LE STICK GAUCHE OU DROIT"; break;
				case 1: title = "2. GACHETTES GRIP (LG / RG)"; desc = "SAISIR, 2E MAIN ET OBJETS DU MONDE"; break;
				case 2: title = "3. HOLSTERS DOS & 2 PISTOLETS"; desc = "EPAULES = 2 ARMES / HANCHES G/D = 2 PISTOLETS"; break;
				case 3: title = "4. GILET TACTIQUE & BRASSARD 3D"; desc = "GRENADES, CLAYMORE, LASER, NVG, HUD POIGNET"; break;
				case 4: title = "5. GACHETTES TIR (LT / RT)"; desc = "TIR (RT), LANCE-GRENADE (GRIP+LT), TOURELLE"; break;
				case 5: title = "6. SELECTEUR DE TIR (2X A / X)"; desc = "AUTO / RAFALE 3 COUPS / COUP PAR COUP"; break;
				case 6: title = "7. RECHARGEMENT PHYSIQUE"; desc = "B/Y EJECTE + GRIP TAILLE + CULASSE"; break;
				case 7: title = "8. SAUT, SPRINT & ACCROUPIR"; desc = "A SAUT / STICK G SPRINT / D BAS"; break;
				case 8: title = "9. MENU & RECENTRAGE (X)"; desc = "CLIC = MENU / MAINTIEN = RECENTRER"; break;
				default: break;
				}
			}
			else
			{
				switch (step)
				{
				case 0: title = "1. MOVE & TURN"; desc = "PUSH THE LEFT OR RIGHT THUMBSTICK"; break;
				case 1: title = "2. GRIP TRIGGERS (LG / RG)"; desc = "GRAB, FOREGRIP & WORLD OBJECTS"; break;
				case 2: title = "3. BACK HOLSTERS & 2 SIDEARMS"; desc = "SHOULDERS = 2 GUNS / L/R HIPS = 2 PISTOLS"; break;
				case 3: title = "4. TACTICAL VEST & 3D CUFF"; desc = "GRENADES, CLAYMORE, LASER, NVG, WRIST HUD"; break;
				case 4: title = "5. FIRE TRIGGERS (LT / RT)"; desc = "FIRE (RT), GRENADE LAUNCHER (GRIP+LT), TURRET"; break;
				case 5: title = "6. FIRE SELECTOR (2X A / X)"; desc = "FULL AUTO / 3-RD BURST / SEMI-AUTO"; break;
				case 6: title = "7. PHYSICAL RELOAD"; desc = "B/Y EJECT + WAIST GRIP + RACK SLIDE"; break;
				case 7: title = "8. JUMP, SPRINT & CROUCH"; desc = "A JUMP / L-STICK SPRINT / R-DOWN"; break;
				case 8: title = "9. MENU & RECENTER (X)"; desc = "TAP = MENU / HOLD = RECENTER"; break;
				default: break;
				}
			}
			c.text_center(int(panel_w) / 2, 290, title, 2, validated ? green : rgba(255, 140, 26, 255));
			c.text_center(int(panel_w) / 2, 320, desc, 1, white);
			const bool is_frame = (fam == hud_controller::family::steam_frame);
			c.text_center(int(panel_w) / 2, 346,
				is_frame
					? (fr ? "GRIP / BOUTON = SUITE  |  MAINTENIR B + D-PAD HAUT POUR PASSER"
					      : "GRIP / BUTTON = NEXT  |  HOLD B + D-PAD UP TO SKIP")
					: (fr ? "GRIP / BOUTON = SUITE  |  MAINTIEN B+Y = PASSER"
					      : "GRIP / BUTTON = NEXT  |  HOLD B+Y = SKIP"),
				1, dim_txt);
		}

		inline void rasterize_hint(std::vector<std::uint32_t>& px, hint_kind kind, bool fr, std::uint64_t now_ms) noexcept
		{
			px.assign(std::size_t(hint_w) * hint_h, rgba(12, 18, 24, 214));
			canvas c{px, int(hint_w), int(hint_h)};
			const float pulse = 0.5f + 0.5f * std::sin(float(now_ms) * 0.010f);
			const unsigned pa = unsigned(160.f + 95.f * pulse);
			const std::uint32_t accent = (kind == hint_kind::holster || kind == hint_kind::grenade_launcher)
				? rgba(76, 204, 245, pa)
				: (kind == hint_kind::air_support ? rgba(96, 255, 148, pa) : rgba(255, 198, 52, pa));
			const std::uint32_t white = rgba(240, 248, 255, 255);
			const std::uint32_t sub = rgba(170, 205, 225, 255);
			const std::uint32_t ring = rgba(120, 175, 200, 220);

			c.border(0, 0, int(hint_w), int(hint_h), 3, accent);
			const int cx = 40, cy = 56;
			if (kind == hint_kind::holster)
			{
				// Mini torso holster icon
				c.circle(cx, cy - 26, 8, rgba(32, 46, 58, 240));
				c.fill(cx - 18, cy - 16, 36, 40, rgba(32, 46, 58, 240));
				c.border(cx - 18, cy - 16, 36, 40, 2, ring);
				c.circle(cx - 16, cy - 12, 6, accent);
				c.circle(cx + 16, cy - 12, 6, accent);
				c.circle(cx + 14, cy + 24, 5, rgba(255, 198, 52, pa));

				c.text(74, 16, "HOLSTER", 2, accent);
				c.text(74, 46, fr ? "EPAULES G/D: ARME" : "L/R SHLD: PRIMARY", 1, white);
				c.text(74, 64, fr ? "HANCHE: PISTOLET" : "HIP: SIDEARM", 1, white);
				c.text(74, 82, "GRIP (LG / RG)", 1, sub);
			}
			else if (kind == hint_kind::air_support)
			{
				// Mini laser designator icon
				c.fill(cx - 16, cy - 10, 20, 26, rgba(32, 46, 58, 240));
				c.border(cx - 16, cy - 10, 20, 26, 2, ring);
				c.line(float(cx + 4), float(cy + 2), float(cx + 24), float(cy + 2), 3.f, accent);
				c.circle(cx + 24, cy + 2, 5, accent);

				c.text(74, 16, fr ? "LASER AIR" : "AIR LASER", 2, accent);
				c.text(74, 46, fr ? "GRIP GILET / OREILLE" : "GRIP VEST / EAR", 1, white);
				c.text(74, 64, fr ? "RT: MARQUER CIBLE" : "RT: MARK TARGET", 1, white);
				c.text(74, 82, fr ? "SOUTIEN COBRA" : "COBRA SUPPORT", 1, sub);
			}
			else if (kind == hint_kind::grenade_launcher || kind == hint_kind::grenade_launcher_reload)
			{
				// Mini underbarrel rifle + grenade tube icon
				c.fill(cx - 20, cy - 12, 42, 10, rgba(46, 62, 76, 240));
				c.border(cx - 20, cy - 12, 42, 10, 1, ring);
				c.fill(cx - 12, cy - 1, 26, 12, rgba(32, 46, 58, 240));
				c.border(cx - 12, cy - 1, 26, 12, 2, accent);
				c.circle(cx + 15, cy + 5, 4, accent);
				c.fill(cx - 18, cy - 2, 6, 16, rgba(46, 62, 76, 240));

				if (kind == hint_kind::grenade_launcher_reload)
				{
					c.text(74, 16, fr ? "RECH. M203" : "RELOAD GL", 2, accent);
					c.text(74, 46, fr ? "TUBE: OUVRIR/FERMER" : "OPEN/CLOSE TUBE", 1, white);
					c.text(74, 64, fr ? "GRIP TAILLE : OBUS" : "WAIST GRIP: ROUND", 1, white);
					c.text(74, 82, fr ? "INSERER DANS TUBE" : "INSERT INTO TUBE", 1, sub);
				}
				else
				{
					c.text(74, 16, fr ? "LANCE-GRENADE" : "M203 / GP-25", 2, accent);
					c.text(74, 46, fr ? "GRIP SOUS LE CANON" : "GRIP UNDERBARREL", 1, white);
					c.text(74, 64, fr ? "LT : TIRER OBUS" : "LT : FIRE ROUND", 1, white);
					c.text(74, 82, fr ? "GRIP TAILLE: OBUS" : "WAIST GRIP: ROUND", 1, sub);
				}
			}
			else
			{
				// Mini controller icon
				c.ellipse_ring(cx, cy - 22, 18, 10, 3, ring);
				c.circle(cx, cy - 2, 15, rgba(32, 46, 58, 240));
				c.fill(cx - 8, cy + 10, 16, 26, rgba(32, 46, 58, 240));
				c.circle(cx + 5, cy - 4, 6, accent);
				c.fill(cx - 14, cy + 14, 5, 16, accent);

				c.text(76, 18, fr ? "RECHARGER" : "RELOAD", 2, accent);
				c.text(76, 48, "B/Y : EJECT", 1, white);
				c.text(76, 66, fr ? "GRIP : TAILLE" : "GRIP : WAIST", 1, white);
				c.text(76, 84, fr ? "GRIP : CULASSE" : "GRIP : SLIDE", 1, sub);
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
				make_tex(hint_w, hint_h, gpu.hint_tex, gpu.hint_srv);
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
			const bool master_on = !enabled_dvar || enabled_dvar->current.enabled;
			if (!master_on)
			{
				active.store(false);
				current_hint.store(hint_kind::none);
				return;
			}
			const auto* map_dvar = game::Dvar_FindVar("mapname");
			const std::string cur_map = (map_dvar && map_dvar->current.string) ? map_dvar->current.string : "";
			const auto* paused = game::Dvar_FindVar("cl_paused");
			const bool playing = game::CL_IsCgameInitialized() && game::g_entities[0].client &&
				(!paused || paused->current.integer == 0);
			in_gameplay.store(playing);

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
			if (enabled_dvar && !enabled_dvar->current.enabled) return;

			const bool show_panel = active.load();
			const auto hk = current_hint.load();
			const bool show_hint = !show_panel && hk != hint_kind::none && in_gameplay.load() &&
				(!hints_dvar || hints_dvar->current.enabled);
			if (!show_panel && !show_hint) return;

			const auto input = controller_input::latest();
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

			const auto now_ms = GetTickCount64();
			const bool fr = game_text::current() == game_text::locale::french;
			const auto& eye_origin = event.model_origins.eyes[event.eye];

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

			// Contextual hand hint above the off-hand controller
			const int off_hand = 1 - int(handedness::dominant());
			if (!input.grip[off_hand].valid) return;
			head_pose_bridge::world_pose wp{};
			if (!head_pose_bridge::tracking_to_world(frame, input.grip[off_hand].tracking, wp)) return;

			const std::array<float, 3> center{
				wp.position[0],
				wp.position[1],
				wp.position[2] + 0.11f * u
			};
			const float dx = frame.head_position[0] - center[0];
			const float dy = frame.head_position[1] - center[1];
			const float dz = frame.head_position[2] - center[2];
			const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
			if (!std::isfinite(len) || len < 0.05f * u || len > 1.8f * u) return;
			const std::array<float, 3> fwd{dx / len, dy / len, dz / len};
			const float hlen = std::hypot(fwd[0], fwd[1]);
			if (hlen < 0.01f) return;
			const std::array<float, 3> right{fwd[1] / hlen, -fwd[0] / hlen, 0.f};
			const std::array<float, 3> up{
				-fwd[2] * right[1],
				fwd[2] * right[0],
				right[0] * fwd[1] - right[1] * fwd[0]
			};

			if ((now_ms - gpu.last_hint_ms) >= 50)
			{
				rasterize_hint(gpu.hint_px, hk, fr, now_ms);
				if (upload_tex(context, gpu.hint_tex.Get(), gpu.hint_px, hint_w, hint_h))
					gpu.last_hint_ms = now_ms;
			}
			if (gpu.last_hint_ms > 0)
				(void)draw_quad(context, target, gpu.hint_srv.Get(), event.width, event.height,
					center, right, up, 0.09f * u, 0.045f * u, eye_origin, vp, 0.90f);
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
