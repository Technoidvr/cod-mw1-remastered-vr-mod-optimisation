#pragma once
#include "../controller_input.hpp"
#include "../head_pose_bridge.hpp"
#include "../handedness.hpp"
#include "../eye_composition.hpp"
#include "../first_person_size.hpp"
#include "../engine_stereo_view.hpp"
#include "../native_conversion_command_list.hpp"
#include "../native_waypoints.hpp"
#include "native_ammunition.hpp"
#include "weapon_fire_selector.hpp"
#include "chest_equipment.hpp"
#include "component/scheduler.hpp"
#include "game/dvars.hpp"
#include "game/game.hpp"
#include <utils/native_memory.hpp>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
#pragma comment(lib, "d3dcompiler.lib")

namespace vr::gameplay::wrist_display
{
	inline constexpr unsigned tex_w = 320, tex_h = 192;

	struct forearm_snapshot
	{
		bool valid{};
		std::array<float, 3> elbow{};
		std::array<float, 3> wrist{};
		std::array<float, 3> palm_n{};
		std::uint64_t reference_generation{};
		std::uint64_t updated_ms{};
	};

	struct telemetry
	{
		bool valid{};
		int mag{};
		int mag_cap{30};
		int reserve{};
		int frag{};
		int tac{};
		int health{100};
		int heading_deg{};
		bool has_obj{};
		int obj_dist_m{};
		float obj_rel_yaw{};
		bool has_claymore{};
		bool has_air_support{};
		std::uint32_t weapon_token{};
		int fire_mode_id{};
		float ambient_light{0.85f};
		bool operator==(const telemetry& o) const noexcept
		{
			return valid == o.valid && mag == o.mag && mag_cap == o.mag_cap &&
				reserve == o.reserve && frag == o.frag && tac == o.tac &&
				health == o.health && heading_deg == o.heading_deg &&
				has_obj == o.has_obj && obj_dist_m == o.obj_dist_m &&
				std::abs(obj_rel_yaw - o.obj_rel_yaw) < 0.04f &&
				has_claymore == o.has_claymore && has_air_support == o.has_air_support &&
				weapon_token == o.weapon_token && fire_mode_id == o.fire_mode_id;
		}
	};

	namespace detail
	{
		inline game::dvar_t* enabled_dvar{};
		inline std::atomic_bool alive{false};
		inline std::mutex mutex;
		inline telemetry published{};
		inline std::uint32_t last_weapon{};
		inline int tracked_mag_cap{30};
		inline std::mutex forearm_mutex;
		inline std::array<forearm_snapshot, 2> forearms{};
		inline eye_composition::consumer_registration registration{};

		struct cuff_vertex
		{
			float pos[3];
			float norm[3];
			float uv[2];
			float part;
		};

		struct cuff_constants
		{
			float basis_x[4]; // cw_right * u
			float basis_y[4]; // normal   * u
			float basis_z[4]; // cw_up    * u
			float center_w[4]; // center - eye_origin, w = backlight
			float vp0[4];
			float vp1[4];
			float vp2[4];
			float vp3[4];
			float head_eye_rel[4]; // head_pos - eye_origin
		};

		inline constexpr char cuff_shader[] = R"(
cbuffer CuffCB : register(b0) {
    float4 basis_x;
    float4 basis_y;
    float4 basis_z;
    float4 center_w;
    float4 vp0;
    float4 vp1;
    float4 vp2;
    float4 vp3;
    float4 head_eye_rel;
};
Texture2D<float4> lcd_tex : register(t0);
SamplerState linear_clamp : register(s0);

struct VSIn {
    float3 pos  : POSITION;
    float3 norm : NORMAL;
    float2 uv   : TEXCOORD0;
    float  part : TEXCOORD1;
};
struct VSOut {
    float4 clip      : SV_Position;
    float3 world_rel : TEXCOORD0;
    float3 world_n   : TEXCOORD1;
    float2 uv        : TEXCOORD2;
    float  part      : TEXCOORD3;
};

VSOut vs(VSIn input) {
    VSOut o;
    float3 world_rel = center_w.xyz
        + input.pos.x * basis_x.xyz
        + input.pos.y * basis_y.xyz
        + input.pos.z * basis_z.xyz;
    float3 ux = normalize(basis_x.xyz);
    float3 uy = normalize(basis_y.xyz);
    float3 uz = normalize(basis_z.xyz);
    o.world_rel = world_rel;
    o.world_n = normalize(input.norm.x * ux + input.norm.y * uy + input.norm.z * uz);
    o.clip = world_rel.x * vp0 + world_rel.y * vp1 + world_rel.z * vp2 + vp3;
    o.uv = input.uv;
    o.part = input.part;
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
    float3 N = normalize(v.world_n);
    float3 V = normalize(head_eye_rel.xyz - v.world_rel);
    float ndv = saturate(dot(N, V));
    float3 L = normalize(float3(0.35, -0.25, 0.90));
    float diff = saturate(dot(N, L) * 0.55 + 0.45);
    float hemi = saturate(N.z * 0.5 + 0.5);
    float env_light = head_eye_rel.w;
    float light = (0.28 + 0.52 * diff + 0.20 * hemi) * env_light;

    float3 col;
    if (v.part < 0.5) {
        // Part 0: Olive-drab woven Cordura nylon cuff strap with stitched seams
        float weave = 0.87 + 0.13 * sin(v.uv.x * 220.0) * sin(v.uv.y * 92.0);
        float rib = 0.94 + 0.06 * sin(v.uv.x * 48.0);
        float3 base = float3(0.21, 0.23, 0.165) * weave * rib;
        float stitch_band = (abs(v.uv.y - 0.075) < 0.014 || abs(v.uv.y - 0.925) < 0.014) ? 1.0 : 0.0;
        float stitch_dash = step(0.45, frac(v.uv.x * 54.0));
        float3 thread_col = float3(0.34, 0.36, 0.27);
        base = lerp(base, thread_col, stitch_band * stitch_dash * 0.78);
        float edge_ao = 0.58 + 0.42 * smoothstep(0.0, 0.14, min(v.uv.y, 1.0 - v.uv.y));
        col = base * light * edge_ao;
    } else if (v.part < 1.5) {
        // Part 1: Matte ruggedized polymer bezel housing & raised lip
        float grain = 0.94 + 0.06 * sin(v.uv.x * 310.0 + v.uv.y * 230.0) * cos(v.uv.y * 190.0);
        float3 base = float3(0.145, 0.168, 0.135) * grain;
        float fresnel = pow(1.0 - ndv, 3.5) * 0.10;
        float3 H = normalize(L + V);
        float spec = pow(saturate(dot(N, H)), 24.0) * 0.08 * env_light;
        col = base * light + float3(0.28, 0.32, 0.26) * (fresnel * env_light + spec);
    } else if (v.part < 1.75) {
        // Part 1.6: Tactile rubberized side control buttons
        float3 base = float3(0.085, 0.092, 0.082);
        float3 H = normalize(L + V);
        float spec = pow(saturate(dot(N, H)), 16.0) * 0.06 * env_light;
        col = base * (light * 1.05) + float3(0.22, 0.24, 0.20) * spec;
    } else {
        // Part 2: Curved recessed phosphor-green LCD glass
        float3 lcd = lcd_tex.Sample(linear_clamp, v.uv).rgb;
        float vig_x = smoothstep(0.0, 0.06, min(v.uv.x, 1.0 - v.uv.x));
        float vig_y = smoothstep(0.0, 0.08, min(v.uv.y, 1.0 - v.uv.y));
        float vig = 0.62 + 0.38 * (vig_x * vig_y);
        float backlight = center_w.w;
        float fresnel = pow(1.0 - ndv, 3.0) * 0.14 * env_light;
        float3 H = normalize(L + V);
        float spec = pow(saturate(dot(N, H)), 48.0) * 0.12 * env_light;
        float3 glass_refl = float3(0.42, 0.54, 0.44) * (fresnel + spec);
        col = lcd * vig * lerp(0.55, 1.0, backlight) * lerp(0.68, 1.05, saturate(env_light)) + glass_refl;
    }
    return float4(to_linear(saturate(col)), 1.0);
}
)";

		struct gpu_state
		{
			Microsoft::WRL::ComPtr<ID3D11Device> device;
			Microsoft::WRL::ComPtr<ID3D11DeviceContext> deferred;
			Microsoft::WRL::ComPtr<ID3D11VertexShader> vs;
			Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;
			Microsoft::WRL::ComPtr<ID3D11InputLayout> layout;
			Microsoft::WRL::ComPtr<ID3D11Buffer> vb;
			Microsoft::WRL::ComPtr<ID3D11Buffer> ib;
			Microsoft::WRL::ComPtr<ID3D11Buffer> cb;
			Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler;
			Microsoft::WRL::ComPtr<ID3D11RasterizerState> raster;
			Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depth_on;
			Microsoft::WRL::ComPtr<ID3D11DepthStencilState> depth_off;
			Microsoft::WRL::ComPtr<ID3D11BlendState> blend;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
			Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
			UINT index_count{};
			std::vector<std::uint32_t> pixels;
			telemetry rendered{};
			std::uint64_t last_upload_ms{};
			bool uploaded{};
			bool ready{};
		};
		inline thread_local gpu_state gpu;

		inline void build_cuff_mesh(std::vector<cuff_vertex>& verts, std::vector<std::uint16_t>& indices)
		{
			verts.clear();
			indices.clear();

			constexpr float pi = 3.14159265f;
			constexpr float deg2rad = pi / 180.f;

			auto cyl = [](float r, float theta, float z) noexcept -> std::array<float, 3>
			{
				return {r * std::sin(theta), r * std::cos(theta), z};
			};
			auto rad_n = [](float theta) noexcept -> std::array<float, 3>
			{
				return {std::sin(theta), std::cos(theta), 0.f};
			};
			auto vsub3 = [](const std::array<float, 3>& a, const std::array<float, 3>& b) noexcept -> std::array<float, 3>
			{
				return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
			};
			auto vcross3 = [](const std::array<float, 3>& a, const std::array<float, 3>& b) noexcept -> std::array<float, 3>
			{
				return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
			};
			auto vnorm3 = [](const std::array<float, 3>& a) noexcept -> std::array<float, 3>
			{
				const float l = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
				return l > 1e-6f ? std::array<float, 3>{a[0] / l, a[1] / l, a[2] / l} : std::array<float, 3>{0.f, 1.f, 0.f};
			};

			// Adds a cyclic quad (p0,p1,p2,p3) guaranteed to be clockwise from outside
			// in our left-handed local basis (X=cw_right, Y=normal, Z=cw_up).
			auto add_quad = [&](const std::array<float, 3>& p0, const std::array<float, 3>& p1,
				const std::array<float, 3>& p2, const std::array<float, 3>& p3,
				const std::array<float, 3>& n0, const std::array<float, 3>& n1,
				const std::array<float, 3>& n2, const std::array<float, 3>& n3,
				const std::array<float, 2>& uv0, const std::array<float, 2>& uv1,
				const std::array<float, 2>& uv2, const std::array<float, 2>& uv3,
				float part, const std::array<float, 3>& out_hint)
			{
				const auto base = static_cast<std::uint16_t>(verts.size());
				verts.push_back({{p0[0], p0[1], p0[2]}, {n0[0], n0[1], n0[2]}, {uv0[0], uv0[1]}, part});
				verts.push_back({{p1[0], p1[1], p1[2]}, {n1[0], n1[1], n1[2]}, {uv1[0], uv1[1]}, part});
				verts.push_back({{p2[0], p2[1], p2[2]}, {n2[0], n2[1], n2[2]}, {uv2[0], uv2[1]}, part});
				verts.push_back({{p3[0], p3[1], p3[2]}, {n3[0], n3[1], n3[2]}, {uv3[0], uv3[1]}, part});
				const auto cr = vcross3(vsub3(p1, p0), vsub3(p2, p0));
				const float d = cr[0] * out_hint[0] + cr[1] * out_hint[1] + cr[2] * out_hint[2];
				if (d >= 0.f)
				{
					indices.push_back(base);
					indices.push_back(static_cast<std::uint16_t>(base + 1));
					indices.push_back(static_cast<std::uint16_t>(base + 2));
					indices.push_back(base);
					indices.push_back(static_cast<std::uint16_t>(base + 2));
					indices.push_back(static_cast<std::uint16_t>(base + 3));
				}
				else
				{
					indices.push_back(base);
					indices.push_back(static_cast<std::uint16_t>(base + 2));
					indices.push_back(static_cast<std::uint16_t>(base + 1));
					indices.push_back(base);
					indices.push_back(static_cast<std::uint16_t>(base + 3));
					indices.push_back(static_cast<std::uint16_t>(base + 2));
				}
			};

			auto add_arc_shell = [&](float r, float t_min, float t_max, float z_min, float z_max,
				int segs, float part, bool map_full_uv)
			{
				for (int i = 0; i < segs; ++i)
				{
					const float u0 = float(i) / float(segs);
					const float u1 = float(i + 1) / float(segs);
					const float t0 = t_min + (t_max - t_min) * u0;
					const float t1 = t_min + (t_max - t_min) * u1;
					const float tm = 0.5f * (t0 + t1);
					const auto n0 = rad_n(t0);
					const auto n1 = rad_n(t1);
					const auto nm = rad_n(tm);
					const float su0 = map_full_uv ? u0 : ((t0 + pi) / (2.f * pi));
					const float su1 = map_full_uv ? u1 : ((t1 + pi) / (2.f * pi));
					add_quad(
						cyl(r, t0, z_max), cyl(r, t1, z_max), cyl(r, t1, z_min), cyl(r, t0, z_min),
						n0, n1, n1, n0,
						{su0, 0.f}, {su1, 0.f}, {su1, 1.f}, {su0, 1.f},
						part, nm);
				}
			};

			// Dimensions (meters around forearm)
			constexpr float r_strap = 0.0430f;
			constexpr float z_strap = 0.0460f; // L_strap = 0.092 m

			constexpr float r_bezel = 0.0485f;
			constexpr float t_bezel = 56.f * deg2rad;
			constexpr float z_bezel = 0.0310f; // L_bezel = 0.062 m
			constexpr float t_bezel_base = 60.f * deg2rad; // slight outward bevel down to strap
			constexpr float z_bezel_base = 0.0340f;

			constexpr float r_screen = 0.0489f;
			constexpr float t_screen = 48.f * deg2rad;
			constexpr float z_screen = 0.0260f; // L_screen = 0.052 m

			constexpr float r_lip = 0.0508f; // raised protective bezel rim around glass

			// ── Part 0: 360-degree olive-drab Cordura cuff strap ──
			add_arc_shell(r_strap, -pi, pi, -z_strap, z_strap, 36, 0.f, true);

			// ── Part 1 (body): 3D matte polymer housing with beveled walls to strap ──
			constexpr int b_segs = 16;
			add_arc_shell(r_bezel, -t_bezel, t_bezel, -z_bezel, z_bezel, b_segs, 1.f, true);

			// Top and bottom beveled caps (connecting r_bezel @ z_bezel down to r_strap @ z_bezel_base)
			for (int i = 0; i < b_segs; ++i)
			{
				const float u0 = float(i) / float(b_segs);
				const float u1 = float(i + 1) / float(b_segs);
				const float t0 = -t_bezel + (2.f * t_bezel) * u0;
				const float t1 = -t_bezel + (2.f * t_bezel) * u1;
				const float tm = 0.5f * (t0 + t1);
				// Top cap (+Z)
				const auto tn = vnorm3({0.55f * std::sin(tm), 0.55f * std::cos(tm), 0.84f});
				add_quad(
					cyl(r_bezel, t0, z_bezel), cyl(r_bezel, t1, z_bezel),
					cyl(r_strap, t1, z_bezel_base), cyl(r_strap, t0, z_bezel_base),
					tn, tn, tn, tn,
					{u0, 0.f}, {u1, 0.f}, {u1, 1.f}, {u0, 1.f},
					1.f, tn);
				// Bottom cap (-Z)
				const auto bn = vnorm3({0.55f * std::sin(tm), 0.55f * std::cos(tm), -0.84f});
				add_quad(
					cyl(r_strap, t0, -z_bezel_base), cyl(r_strap, t1, -z_bezel_base),
					cyl(r_bezel, t1, -z_bezel), cyl(r_bezel, t0, -z_bezel),
					bn, bn, bn, bn,
					{u0, 0.f}, {u1, 0.f}, {u1, 1.f}, {u0, 1.f},
					1.f, bn);
			}

			// Left and right beveled side walls (connecting r_bezel @ ±t_bezel down to r_strap @ ±t_bezel_base)
			{
				const auto ln = vnorm3({-std::cos(t_bezel), std::sin(t_bezel), 0.f});
				add_quad(
					cyl(r_strap, -t_bezel_base, z_bezel_base), cyl(r_bezel, -t_bezel, z_bezel),
					cyl(r_bezel, -t_bezel, -z_bezel), cyl(r_strap, -t_bezel_base, -z_bezel_base),
					ln, ln, ln, ln,
					{0.f, 0.f}, {1.f, 0.f}, {1.f, 1.f}, {0.f, 1.f},
					1.f, ln);
				const auto rn = vnorm3({std::cos(t_bezel), std::sin(t_bezel), 0.f});
				add_quad(
					cyl(r_bezel, t_bezel, z_bezel), cyl(r_strap, t_bezel_base, z_bezel_base),
					cyl(r_strap, t_bezel_base, -z_bezel_base), cyl(r_bezel, t_bezel, -z_bezel),
					rn, rn, rn, rn,
					{0.f, 0.f}, {1.f, 0.f}, {1.f, 1.f}, {0.f, 1.f},
					1.f, rn);
			}

			// Two small tactile side buttons along the top housing rim (+Z edge)
			for (int b = 0; b < 2; ++b)
			{
				const float bt0 = (b == 0 ? -0.46f : 0.14f);
				const float bt1 = bt0 + 0.30f;
				const float bz0 = z_bezel - 0.001f;
				const float bz1 = z_bezel + 0.0042f;
				const float br0 = r_strap + 0.0018f;
				const float br1 = r_bezel - 0.0010f;
				const float btm = 0.5f * (bt0 + bt1);
				const auto n_out = rad_n(btm);
				const auto n_top = std::array<float, 3>{0.f, 0.f, 1.f};
				const auto n_l = vnorm3({-std::cos(bt0), std::sin(bt0), 0.f});
				const auto n_r = vnorm3({std::cos(bt1), std::sin(bt1), 0.f});
				// Top face (+Z)
				add_quad(cyl(br1, bt0, bz1), cyl(br1, bt1, bz1), cyl(br0, bt1, bz1), cyl(br0, bt0, bz1),
					n_top, n_top, n_top, n_top, {0.f, 0.f}, {1.f, 0.f}, {1.f, 1.f}, {0.f, 1.f}, 1.6f, n_top);
				// Outer radial face
				add_quad(cyl(br1, bt0, bz1), cyl(br1, bt1, bz1), cyl(br1, bt1, bz0), cyl(br1, bt0, bz0),
					n_out, n_out, n_out, n_out, {0.f, 0.f}, {1.f, 0.f}, {1.f, 1.f}, {0.f, 1.f}, 1.6f, n_out);
				// Left & right button walls
				add_quad(cyl(br0, bt0, bz1), cyl(br1, bt0, bz1), cyl(br1, bt0, bz0), cyl(br0, bt0, bz0),
					n_l, n_l, n_l, n_l, {0.f, 0.f}, {1.f, 0.f}, {1.f, 1.f}, {0.f, 1.f}, 1.6f, n_l);
				add_quad(cyl(br1, bt1, bz1), cyl(br0, bt1, bz1), cyl(br0, bt1, bz0), cyl(br1, bt1, bz0),
					n_r, n_r, n_r, n_r, {0.f, 0.f}, {1.f, 0.f}, {1.f, 1.f}, {0.f, 1.f}, 1.6f, n_r);
			}

			// ── Part 2: Curved recessed phosphor-green LCD screen ──
			add_arc_shell(r_screen, -t_screen, t_screen, -z_screen, z_screen, b_segs, 2.f, true);

			// ── Part 1 (raised perimeter bezel lip, drawn last for recessed glass look) ──
			constexpr float t_lip = 55.f * deg2rad;
			constexpr float z_lip = 0.0300f;
			// Top rail & bottom rail outer faces
			add_arc_shell(r_lip, -t_lip, t_lip, z_screen, z_lip, b_segs, 1.f, true);
			add_arc_shell(r_lip, -t_lip, t_lip, -z_lip, -z_screen, b_segs, 1.f, true);
			// Left & right rail outer faces
			add_arc_shell(r_lip, -t_lip, -t_screen, -z_screen, z_screen, 2, 1.f, true);
			add_arc_shell(r_lip, t_screen, t_lip, -z_screen, z_screen, 2, 1.f, true);
			// Top/bottom lip outer caps and inner recessed walls around glass
			for (int i = 0; i < b_segs; ++i)
			{
				const float u0 = float(i) / float(b_segs);
				const float u1 = float(i + 1) / float(b_segs);
				const float t0 = -t_lip + (2.f * t_lip) * u0;
				const float t1 = -t_lip + (2.f * t_lip) * u1;
				const std::array<float, 3> nz_p{0.f, 0.f, 1.f};
				const std::array<float, 3> nz_n{0.f, 0.f, -1.f};
				add_quad(cyl(r_lip, t0, z_lip), cyl(r_lip, t1, z_lip), cyl(r_bezel, t1, z_lip), cyl(r_bezel, t0, z_lip),
					nz_p, nz_p, nz_p, nz_p, {u0, 0.f}, {u1, 0.f}, {u1, 1.f}, {u0, 1.f}, 1.f, nz_p);
				add_quad(cyl(r_bezel, t0, -z_lip), cyl(r_bezel, t1, -z_lip), cyl(r_lip, t1, -z_lip), cyl(r_lip, t0, -z_lip),
					nz_n, nz_n, nz_n, nz_n, {u0, 0.f}, {u1, 0.f}, {u1, 1.f}, {u0, 1.f}, 1.f, nz_n);
			}
			for (int i = 0; i < b_segs; ++i)
			{
				const float u0 = float(i) / float(b_segs);
				const float u1 = float(i + 1) / float(b_segs);
				const float t0 = -t_screen + (2.f * t_screen) * u0;
				const float t1 = -t_screen + (2.f * t_screen) * u1;
				const std::array<float, 3> nz_p{0.f, 0.f, 1.f};
				const std::array<float, 3> nz_n{0.f, 0.f, -1.f};
				// Inner top wall facing -Z (down into screen)
				add_quad(cyl(r_lip, t0, z_screen), cyl(r_lip, t1, z_screen), cyl(r_screen, t1, z_screen), cyl(r_screen, t0, z_screen),
					nz_n, nz_n, nz_n, nz_n, {u0, 0.f}, {u1, 0.f}, {u1, 1.f}, {u0, 1.f}, 1.f, nz_n);
				// Inner bottom wall facing +Z (up into screen)
				add_quad(cyl(r_screen, t0, -z_screen), cyl(r_screen, t1, -z_screen), cyl(r_lip, t1, -z_screen), cyl(r_lip, t0, -z_screen),
					nz_p, nz_p, nz_p, nz_p, {u0, 0.f}, {u1, 0.f}, {u1, 1.f}, {u0, 1.f}, 1.f, nz_p);
			}
			// Outer & inner side walls of left/right raised lip rails
			{
				const auto l_out = vnorm3({-std::cos(t_lip), std::sin(t_lip), 0.f});
				const auto r_out = vnorm3({std::cos(t_lip), std::sin(t_lip), 0.f});
				const auto l_in = vnorm3({std::cos(t_screen), -std::sin(t_screen), 0.f});
				const auto r_in = vnorm3({-std::cos(t_screen), -std::sin(t_screen), 0.f});
				add_quad(cyl(r_bezel, -t_lip, z_lip), cyl(r_lip, -t_lip, z_lip), cyl(r_lip, -t_lip, -z_lip), cyl(r_bezel, -t_lip, -z_lip),
					l_out, l_out, l_out, l_out, {0.f, 0.f}, {1.f, 0.f}, {1.f, 1.f}, {0.f, 1.f}, 1.f, l_out);
				add_quad(cyl(r_lip, t_lip, z_lip), cyl(r_bezel, t_lip, z_lip), cyl(r_bezel, t_lip, -z_lip), cyl(r_lip, t_lip, -z_lip),
					r_out, r_out, r_out, r_out, {0.f, 0.f}, {1.f, 0.f}, {1.f, 1.f}, {0.f, 1.f}, 1.f, r_out);
				add_quad(cyl(r_lip, -t_screen, z_screen), cyl(r_screen, -t_screen, z_screen), cyl(r_screen, -t_screen, -z_screen), cyl(r_lip, -t_screen, -z_screen),
					l_in, l_in, l_in, l_in, {0.f, 0.f}, {1.f, 0.f}, {1.f, 1.f}, {0.f, 1.f}, 1.f, l_in);
				add_quad(cyl(r_screen, t_screen, z_screen), cyl(r_lip, t_screen, z_screen), cyl(r_lip, t_screen, -z_screen), cyl(r_screen, t_screen, -z_screen),
					r_in, r_in, r_in, r_in, {0.f, 0.f}, {1.f, 0.f}, {1.f, 1.f}, {0.f, 1.f}, 1.f, r_in);
			}
		}

		inline std::uint32_t rgba(unsigned r, unsigned g, unsigned b, unsigned a = 255) noexcept
		{
			return (std::min(r, 255u)) | (std::min(g, 255u) << 8) | (std::min(b, 255u) << 16) | (std::min(a, 255u) << 24);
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
			case ':': return {0x00,0x04,0x04,0x00,0x04,0x04,0x00};
			case '.': return {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C};
			case '%': return {0x19,0x1A,0x02,0x04,0x08,0x0B,0x13};
			default:  return {0,0,0,0,0,0,0};
			}
		}

		inline void fill_rect(std::vector<std::uint32_t>& px, int x0, int y0, int w, int h, std::uint32_t col) noexcept
		{
			const int x1 = std::min<int>(int(tex_w), x0 + w);
			const int y1 = std::min<int>(int(tex_h), y0 + h);
			x0 = std::max(0, x0);
			y0 = std::max(0, y0);
			for (int y = y0; y < y1; ++y)
				for (int x = x0; x < x1; ++x)
					px[std::size_t(y) * tex_w + std::size_t(x)] = col;
		}

		inline void draw_border(std::vector<std::uint32_t>& px, int x0, int y0, int w, int h, int t, std::uint32_t col) noexcept
		{
			fill_rect(px, x0, y0, w, t, col);
			fill_rect(px, x0, y0 + h - t, w, t, col);
			fill_rect(px, x0, y0, t, h, col);
			fill_rect(px, x0 + w - t, y0, t, h, col);
		}

		inline void draw_line(std::vector<std::uint32_t>& px, float x0, float y0, float x1, float y1, float thick, std::uint32_t col) noexcept
		{
			const float dx = x1 - x0, dy = y1 - y0;
			const float steps = std::max(std::abs(dx), std::abs(dy));
			const int n = std::max(1, int(std::ceil(steps)));
			const int r = std::max(0, int(thick * 0.5f));
			for (int i = 0; i <= n; ++i)
			{
				const float t = float(i) / float(n);
				const int cx = int(std::lround(x0 + dx * t));
				const int cy = int(std::lround(y0 + dy * t));
				fill_rect(px, cx - r, cy - r, r * 2 + 1, r * 2 + 1, col);
			}
		}

		inline void draw_text(std::vector<std::uint32_t>& px, int x, int y, const char* text, int scale, std::uint32_t col) noexcept
		{
			int cx = x;
			for (const char* p = text; *p; ++p)
			{
				const auto g = glyph(*p);
				for (int row = 0; row < 7; ++row)
					for (int col_i = 0; col_i < 5; ++col_i)
						if (g[std::size_t(row)] & (1u << (4 - col_i)))
							fill_rect(px, cx + col_i * scale, y + row * scale, scale, scale, col);
				cx += 6 * scale;
			}
		}

		inline const char* cardinal(int deg) noexcept
		{
			static constexpr const char* dirs[]{"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
			const int idx = ((deg + 22) % 360) / 45;
			return dirs[std::clamp(idx, 0, 7)];
		}

		// Pure recessed 2007 military phosphor-green LCD glass (surrounded by real 3D bezel mesh)
		inline void rasterize(std::vector<std::uint32_t>& px, const telemetry& t, bool blink_on) noexcept
		{
			const std::uint32_t bg = rgba(6, 16, 10);
			const std::uint32_t bg_alt = rgba(4, 12, 7);
			const std::uint32_t ph_bright = rgba(118, 255, 138);
			const std::uint32_t ph_mid = rgba(58, 175, 78);
			const std::uint32_t ph_dim = rgba(26, 78, 38);
			const std::uint32_t amber = rgba(255, 198, 52);
			const std::uint32_t red = rgba(255, 68, 52);

			px.assign(std::size_t(tex_w) * tex_h, bg);
			for (int y = 0; y < int(tex_h); y += 2)
				fill_rect(px, 0, y, int(tex_w), 1, bg_alt);
			draw_border(px, 4, 4, int(tex_w) - 8, int(tex_h) - 8, 2, ph_dim);

			// Top bar: TAC | HDG | VIT
			draw_text(px, 14, 16, "TAC", 1, ph_mid);
			char buf[64]{};
			std::snprintf(buf, sizeof(buf), "%03d %s", t.heading_deg, cardinal(t.heading_deg));
			draw_text(px, 84, 13, buf, 2, ph_bright);

			draw_text(px, 198, 16, "VIT", 1, ph_mid);
			const int h_segs = std::clamp((t.health + 12) / 13, 0, 8);
			const std::uint32_t h_col = t.health <= 30 ? red : (t.health <= 60 ? amber : ph_bright);
			for (int i = 0; i < 8; ++i)
				fill_rect(px, 222 + i * 10, 14, 8, 11, i < h_segs ? h_col : ph_dim);
			fill_rect(px, 8, 34, int(tex_w) - 16, 2, ph_dim);

			// Left main panel: AMMO + live fire selector badge
			draw_text(px, 14, 42, "AMMO", 1, ph_mid);
			if (t.fire_mode_id > 0)
			{
				const char* ml = t.fire_mode_id == 1 ? "AUTO" : (t.fire_mode_id == 2 ? "3-RD" : "SEMI");
				fill_rect(px, 108, 39, 54, 13, ph_dim);
				draw_text(px, 114, 42, ml, 1, t.fire_mode_id == 1 ? ph_bright : amber);
			}
			const bool low = t.mag_cap > 0 && float(t.mag) / float(t.mag_cap) < 0.30f;
			const std::uint32_t ammo_col = t.mag == 0 ? (blink_on ? red : ph_dim) : (low ? amber : ph_bright);
			if (t.mag == 0 && blink_on)
				draw_text(px, 16, 58, "RLD", 4, red);
			else
			{
				std::snprintf(buf, sizeof(buf), "%d", t.mag);
				draw_text(px, 16, 56, buf, 4, ammo_col);
			}
			std::snprintf(buf, sizeof(buf), "/%d", t.reserve);
			draw_text(px, 100, 72, buf, 2, ph_mid);

			const int a_segs = t.mag_cap > 0 ? std::clamp((t.mag * 12 + t.mag_cap - 1) / t.mag_cap, 0, 12) : 0;
			for (int i = 0; i < 12; ++i)
				fill_rect(px, 14 + i * 12, 104, 10, 16, i < a_segs ? ammo_col : ph_dim);

			fill_rect(px, 170, 38, 2, 92, ph_dim);

			// Right main panel: ORDNANCE
			draw_text(px, 180, 42, "ORDNANCE", 1, ph_mid);
			std::snprintf(buf, sizeof(buf), "FRG %d", t.frag);
			draw_text(px, 180, 60, buf, 2, t.frag > 0 ? ph_bright : ph_dim);
			std::snprintf(buf, sizeof(buf), "TAC %d", t.tac);
			draw_text(px, 180, 84, buf, 2, t.tac > 0 ? ph_bright : ph_dim);
			if (t.has_claymore)
			{
				fill_rect(px, 180, 106, 48, 18, ph_dim);
				draw_text(px, 186, 111, "CLY", 1, ph_bright);
			}
			if (t.has_air_support)
			{
				fill_rect(px, 238, 106, 48, 18, amber);
				draw_text(px, 244, 111, "AIR", 1, bg);
			}

			// Bottom NAV bar
			fill_rect(px, 8, 132, int(tex_w) - 16, 2, ph_dim);
			draw_text(px, 14, 150, "NAV", 2, ph_mid);
			if (t.has_obj)
			{
				const float cx = 112.f, cy = 158.f;
				const float s = std::sin(t.obj_rel_yaw), c = std::cos(t.obj_rel_yaw);
				const float tip_x = cx - s * 14.f, tip_y = cy - c * 14.f;
				const float lx = cx - s * (-10.f) - c * 10.f, ly = cy - c * (-10.f) + s * 10.f;
				const float rx = cx - s * (-10.f) + c * 10.f, ry = cy - c * (-10.f) - s * 10.f;
				draw_line(px, lx, ly, tip_x, tip_y, 3.f, amber);
				draw_line(px, rx, ry, tip_x, tip_y, 3.f, amber);
				draw_line(px, cx + s * 8.f, cy + c * 8.f, tip_x, tip_y, 2.f, amber);
				std::snprintf(buf, sizeof(buf), "OBJ %dM", t.obj_dist_m);
				draw_text(px, 144, 150, buf, 2, amber);
			}
			else
			{
				draw_text(px, 100, 150, "NO SIGNAL", 2, ph_dim);
			}
		}

		inline void sample() noexcept
		{
			if (!alive.load() || !game::CL_IsCgameInitialized() || !game::g_entities[0].client)
			{
				const std::lock_guard lock(mutex);
				published = {};
				return;
			}
			const auto* ps = game::g_entities[0].client;
			const auto* ps_bytes = reinterpret_cast<const std::byte*>(ps);
			telemetry t{};
			t.valid = true;

			const auto ammo = weapons::native_ammunition::observe(ps);
			if (ammo.valid)
			{
				t.weapon_token = ammo.weapon;
				t.mag = std::max(0, ammo.loaded);
				t.reserve = std::max(0, ammo.reserve);
				if (ammo.weapon != last_weapon)
				{
					last_weapon = ammo.weapon;
					tracked_mag_cap = std::max(1, t.mag);
				}
				else if (t.mag > tracked_mag_cap)
					tracked_mag_cap = t.mag;
				t.mag_cap = tracked_mag_cap;
				t.fire_mode_id = weapons::fire_selector::current_label_id();
			}

			std::array<std::byte, 0x3bc> offhand_bytes{};
			if (utils::native_memory::read_bytes(offhand_bytes.data(), ps_bytes, offhand_bytes.size()))
			{
				const auto items = equipment::selected_chest_items(offhand_bytes);
				if (items[0])
				{
					const auto a = weapons::native_ammunition::observe_carried(ps, items[0]);
					if (a.valid) t.tac = std::max(0, a.loaded + a.reserve);
				}
				if (items[1])
				{
					const auto a = weapons::native_ammunition::observe_carried(ps, items[1]);
					if (a.valid) t.frag = std::max(0, a.loaded + a.reserve);
				}
			}

			int raw_hp = 100;
			if (utils::native_memory::read_bytes(&raw_hp, ps_bytes + 0x1dc, sizeof(raw_hp)))
				t.health = std::clamp(raw_hp, 0, 100);

			std::array<std::uint32_t, 8> slots{};
			if (utils::native_memory::read_bytes(slots.data(), ps_bytes + 0x1de0, sizeof(slots)))
			{
				for (unsigned i = 0; i < 4; ++i)
				{
					if (slots[i] != 1 || !slots[4 + i] || slots[4 + i] > 511) continue;
					const auto* def = game::weapon_defs[slots[4 + i]];
					if (!def || !def->szInternalName) continue;
					const std::string_view name(def->szInternalName);
					if (name == "claymore")
					{
						const auto a = weapons::native_ammunition::observe_carried(ps, slots[4 + i]);
						if (a.valid && (a.loaded + a.reserve) > 0) t.has_claymore = true;
					}
					else if (name == "cobra_air_support")
						t.has_air_support = true;
				}
			}

			head_pose_bridge::spatial_frame frame{};
			float yaw_rad = 0.f;
			if (head_pose_bridge::get_spatial_frame(frame))
			{
				yaw_rad = std::atan2(frame.head_yaw_axis[0][1], frame.head_yaw_axis[0][0]);
				int deg = int(std::lround(-yaw_rad * 57.2957795f));
				deg = ((deg % 360) + 360) % 360;
				t.heading_deg = deg;
				std::array<float, 3> obj{};
				if (native_waypoints::latest_objective(obj) && frame.units_per_meter > 0.f)
				{
					const float dx = obj[0] - frame.head_position[0];
					const float dy = obj[1] - frame.head_position[1];
					const float dz = obj[2] - frame.head_position[2];
					const float dist_u = std::sqrt(dx * dx + dy * dy + dz * dz);
					if (std::isfinite(dist_u) && dist_u > 0.f)
					{
						t.has_obj = true;
						t.obj_dist_m = int(std::lround(dist_u / frame.units_per_meter));
						const float obj_yaw = std::atan2(dy, dx);
						float rel = obj_yaw - yaw_rad;
						while (rel > 3.14159265f) rel -= 6.2831853f;
						while (rel < -3.14159265f) rel += 6.2831853f;
						t.obj_rel_yaw = rel;
					}
				}
				if (frame.units_per_meter > 0.f)
				{
					static float smoothed_ambient = 0.85f;
					const float u_m = frame.units_per_meter;
					game::Bounds pb{};
					pb.halfSize[0] = pb.halfSize[1] = pb.halfSize[2] = 0.05f * u_m;
					const std::array<float, 3> roof_end{frame.head_position[0], frame.head_position[1], frame.head_position[2] + 10.0f * u_m};
					const std::array<float, 3> sun_end{
						frame.head_position[0] + 0.35f * 14.0f * u_m,
						frame.head_position[1] - 0.25f * 14.0f * u_m,
						frame.head_position[2] + 0.90f * 14.0f * u_m
					};
					game::trace_t tr_roof{}, tr_sun{};
					game::G_TraceCapsule(&tr_roof, frame.head_position.data(), roof_end.data(), &pb, 0, 0x280e831);
					game::G_TraceCapsule(&tr_sun, frame.head_position.data(), sun_end.data(), &pb, 0, 0x280e831);
					const bool indoor = tr_roof.fraction < 0.99f;
					const bool shadowed = tr_sun.fraction < 0.99f;
					float target_light = indoor ? (shadowed ? 0.38f : 0.62f) : (shadowed ? 0.68f : 1.00f);
					if (const auto* sun_dvar = game::Dvar_FindVar("r_lightTweakSunLight"); sun_dvar && std::isfinite(sun_dvar->current.value))
						target_light *= std::clamp(0.65f + sun_dvar->current.value * 0.20f, 0.55f, 1.25f);
					target_light = std::clamp(target_light, 0.24f, 1.15f);
					smoothed_ambient += (target_light - smoothed_ambient) * 0.14f;
					t.ambient_light = smoothed_ambient;
				}
			}
			const std::lock_guard lock(mutex);
			published = t;
		}

		inline bool ensure_gpu(ID3D11Device* device) noexcept
		{
			if (gpu.device.Get() == device) return gpu.ready;
			gpu = {};
			gpu.device = device;

			Microsoft::WRL::ComPtr<ID3DBlob> vs_blob, ps_blob, err_blob;
			if (FAILED(D3DCompile(cuff_shader, sizeof(cuff_shader) - 1, "wrist-cuff", nullptr, nullptr, "vs", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vs_blob, &err_blob)) ||
				FAILED(D3DCompile(cuff_shader, sizeof(cuff_shader) - 1, "wrist-cuff", nullptr, nullptr, "ps", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps_blob, &err_blob)) ||
				FAILED(device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &gpu.vs)) ||
				FAILED(device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &gpu.ps)) ||
				FAILED(device->CreateDeferredContext(0, &gpu.deferred)))
				return false;

			const D3D11_INPUT_ELEMENT_DESC elem[]{
				{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, static_cast<UINT>(offsetof(cuff_vertex, pos)), D3D11_INPUT_PER_VERTEX_DATA, 0},
				{"NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, static_cast<UINT>(offsetof(cuff_vertex, norm)), D3D11_INPUT_PER_VERTEX_DATA, 0},
				{"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, static_cast<UINT>(offsetof(cuff_vertex, uv)), D3D11_INPUT_PER_VERTEX_DATA, 0},
				{"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT,       0, static_cast<UINT>(offsetof(cuff_vertex, part)), D3D11_INPUT_PER_VERTEX_DATA, 0},
			};
			if (FAILED(device->CreateInputLayout(elem, 4, vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), &gpu.layout)))
				return false;

			std::vector<cuff_vertex> verts;
			std::vector<std::uint16_t> indices;
			build_cuff_mesh(verts, indices);
			gpu.index_count = static_cast<UINT>(indices.size());

			D3D11_BUFFER_DESC vbd{};
			vbd.ByteWidth = static_cast<UINT>(verts.size() * sizeof(cuff_vertex));
			vbd.Usage = D3D11_USAGE_IMMUTABLE;
			vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
			D3D11_SUBRESOURCE_DATA vsd{verts.data(), 0, 0};

			D3D11_BUFFER_DESC ibd{};
			ibd.ByteWidth = static_cast<UINT>(indices.size() * sizeof(std::uint16_t));
			ibd.Usage = D3D11_USAGE_IMMUTABLE;
			ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
			D3D11_SUBRESOURCE_DATA isd{indices.data(), 0, 0};

			D3D11_BUFFER_DESC cbd{};
			cbd.ByteWidth = static_cast<UINT>(sizeof(cuff_constants));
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
			rast.CullMode = D3D11_CULL_BACK;
			rast.FrontCounterClockwise = FALSE;
			rast.DepthClipEnable = TRUE;

			D3D11_DEPTH_STENCIL_DESC ds_on{};
			ds_on.DepthEnable = TRUE;
			ds_on.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
			ds_on.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;

			D3D11_DEPTH_STENCIL_DESC ds_off{};
			ds_off.DepthEnable = FALSE;
			ds_off.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;

			D3D11_BLEND_DESC blend{};
			blend.RenderTarget[0].BlendEnable = FALSE;
			blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

			D3D11_TEXTURE2D_DESC tdesc{};
			tdesc.Width = tex_w;
			tdesc.Height = tex_h;
			tdesc.MipLevels = 1;
			tdesc.ArraySize = 1;
			tdesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			tdesc.SampleDesc = {1, 0};
			tdesc.Usage = D3D11_USAGE_DYNAMIC;
			tdesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			tdesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

			gpu.ready =
				SUCCEEDED(device->CreateBuffer(&vbd, &vsd, &gpu.vb)) &&
				SUCCEEDED(device->CreateBuffer(&ibd, &isd, &gpu.ib)) &&
				SUCCEEDED(device->CreateBuffer(&cbd, nullptr, &gpu.cb)) &&
				SUCCEEDED(device->CreateSamplerState(&samp, &gpu.sampler)) &&
				SUCCEEDED(device->CreateRasterizerState(&rast, &gpu.raster)) &&
				SUCCEEDED(device->CreateDepthStencilState(&ds_on, &gpu.depth_on)) &&
				SUCCEEDED(device->CreateDepthStencilState(&ds_off, &gpu.depth_off)) &&
				SUCCEEDED(device->CreateBlendState(&blend, &gpu.blend)) &&
				SUCCEEDED(device->CreateTexture2D(&tdesc, nullptr, &gpu.texture)) &&
				SUCCEEDED(device->CreateShaderResourceView(gpu.texture.Get(), nullptr, &gpu.srv));
			return gpu.ready;
		}

		inline void compose(const eye_composition::event& event, ID3D11DeviceContext* context,
			ID3D11ShaderResourceView*, ID3D11RenderTargetView* target) noexcept
		{
			if (!alive.load() || !context || !target || event.eye >= 2 ||
				!event.width || !event.height || event.width > 16384 || event.height > 16384 ||
				context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
				return;
			if (enabled_dvar && !enabled_dvar->current.enabled) return;
			telemetry t{};
			{
				const std::lock_guard lock(mutex);
				t = published;
			}
			if (!t.valid) return;
			const auto input = controller_input::latest();
			head_pose_bridge::spatial_frame frame{};
			if (!input.focused || !head_pose_bridge::get_spatial_frame(frame) || frame.generation != input.reference_generation) return;
			const int wrist_hand = 1 - int(handedness::dominant());
			if (!input.grip[wrist_hand].valid) return;
			head_pose_bridge::world_pose wp{};
			if (!head_pose_bridge::tracking_to_world(frame, input.grip[wrist_hand].tracking, wp)) return;

			const auto vadd = [](const std::array<float, 3>& a, const std::array<float, 3>& b) noexcept { return std::array<float, 3>{a[0] + b[0], a[1] + b[1], a[2] + b[2]}; };
			const auto vsub = [](const std::array<float, 3>& a, const std::array<float, 3>& b) noexcept { return std::array<float, 3>{a[0] - b[0], a[1] - b[1], a[2] - b[2]}; };
			const auto vmul = [](const std::array<float, 3>& a, float s) noexcept { return std::array<float, 3>{a[0] * s, a[1] * s, a[2] * s}; };
			const auto vdot = [](const std::array<float, 3>& a, const std::array<float, 3>& b) noexcept { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
			const auto vcross = [](const std::array<float, 3>& a, const std::array<float, 3>& b) noexcept { return std::array<float, 3>{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; };
			const auto vnorm = [&](const std::array<float, 3>& a) noexcept { const float l = std::sqrt(vdot(a, a)); return l > 0.0001f ? vmul(a, 1.f / l) : std::array<float, 3>{0, 0, 1}; };

			const float u = frame.units_per_meter;
			if (!std::isfinite(u) || u <= 0.f) return;

			const auto raw_n = vadd(vmul(wp.axis[1], wrist_hand == 0 ? -0.92f : 0.92f), vmul(wp.axis[2], -0.39f));
			const auto fallback_normal = vnorm(raw_n);
			auto normal = fallback_normal;
			// Fallback: cylinder wraps around forearm centered behind controller grip
			auto center = vsub(wp.position, vmul(wp.axis[0], 0.125f * u));
			// Preserve user's 90-degree clockwise screen orientation
			const auto s_right = wrist_hand == 0 ? wp.axis[0] : vmul(wp.axis[0], -1.f);
			const auto s_up = vnorm(vcross(fallback_normal, s_right));
			const auto s_right_ortho = vnorm(vcross(s_up, fallback_normal));
			auto cw_right = vmul(s_up, -1.f);
			auto cw_up = s_right_ortho;

			forearm_snapshot snap{};
			{
				const std::lock_guard lock(forearm_mutex);
				snap = forearms[wrist_hand];
			}
			const auto sample_now_ms = GetTickCount64();
			const bool has_forearm = snap.valid && event.model_origins.valid &&
				snap.reference_generation == frame.generation &&
				sample_now_ms >= snap.updated_ms && (sample_now_ms - snap.updated_ms) <= 500;
			if (has_forearm)
			{
				const auto elbow_w = vadd(event.model_origins.placement, snap.elbow);
				const auto wrist_w = vadd(event.model_origins.placement, snap.wrist);
				const auto forearm_vec = vsub(wrist_w, elbow_w);
				const float forearm_len = std::sqrt(vdot(forearm_vec, forearm_vec));
				if (std::isfinite(forearm_len) && forearm_len > 0.08f * u && forearm_len < 0.70f * u)
				{
					const auto forearm_dir = vmul(forearm_vec, 1.f / forearm_len);
					const float back_from_wrist = std::clamp(0.085f * u, forearm_len * 0.25f, forearm_len * 0.45f);
					center = vsub(wrist_w, vmul(forearm_dir, back_from_wrist));
					cw_up = wrist_hand == 0 ? forearm_dir : vmul(forearm_dir, -1.f);
					const auto snap_n = (vdot(snap.palm_n, snap.palm_n) > 1e-4f) ? snap.palm_n : raw_n;
					const auto proj_n = vsub(snap_n, vmul(forearm_dir, vdot(snap_n, forearm_dir)));
					normal = vdot(proj_n, proj_n) > 1e-4f ? vnorm(proj_n) : fallback_normal;
					cw_right = vnorm(vcross(cw_up, normal));
				}
			}

			const auto to_head = vsub(frame.head_position, center);
			const float dist_m = std::sqrt(vdot(to_head, to_head)) / u;
			if (!std::isfinite(dist_m) || dist_m > 1.15f) return;

			const float facing = vdot(normal, vnorm(to_head));
			const float backlight = std::clamp((facing - 0.05f) / 0.45f, 0.18f, 1.0f);

			std::array<float, 16> vp{};
			std::memcpy(vp.data(), event.views.eyes[event.eye].bytes.data() + engine_stereo_view::h2_current_view_projection_offset, sizeof(vp));
			for (const float f : vp)
				if (!std::isfinite(f)) return;

			Microsoft::WRL::ComPtr<ID3D11Device> device, owner;
			context->GetDevice(&device);
			target->GetDevice(&owner);
			if (!device || owner.Get() != device.Get() || !ensure_gpu(device.Get())) return;

			const auto now_ms = GetTickCount64();
			const bool blink_on = ((now_ms / 400) & 1) == 0;
			if (!gpu.uploaded || !(t == gpu.rendered) || (now_ms - gpu.last_upload_ms) >= 120)
			{
				rasterize(gpu.pixels, t, blink_on);
				D3D11_MAPPED_SUBRESOURCE mapped{};
				if (SUCCEEDED(context->Map(gpu.texture.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
				{
					const auto row_bytes = tex_w * 4;
					for (unsigned y = 0; y < tex_h; ++y)
						std::memcpy(static_cast<std::byte*>(mapped.pData) + y * mapped.RowPitch,
							gpu.pixels.data() + std::size_t(y) * tex_w, row_bytes);
					context->Unmap(gpu.texture.Get(), 0);
					gpu.rendered = t;
					gpu.last_upload_ms = now_ms;
					gpu.uploaded = true;
				}
			}
			if (!gpu.uploaded) return;

			bool use_depth = false;
			if (event.scene_depth)
			{
				event.scene_depth->GetDevice(&owner);
				if (owner.Get() == device.Get())
				{
					Microsoft::WRL::ComPtr<ID3D11Resource> res;
					Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
					D3D11_TEXTURE2D_DESC d{};
					event.scene_depth->GetResource(&res);
					if (SUCCEEDED(res.As(&tex)))
					{
						tex->GetDesc(&d);
						if (d.Width == event.width && d.Height == event.height && d.SampleDesc.Count == 1)
							use_depth = true;
					}
				}
			}

			const auto& eye_origin = event.model_origins.eyes[event.eye];
			const float r_scale = std::clamp(first_person_size::hand_value(), 0.75f, 1.15f);
			cuff_constants cb{};
			for (int i = 0; i < 3; ++i)
			{
				cb.basis_x[i] = cw_right[i] * u * r_scale;
				cb.basis_y[i] = normal[i] * u * r_scale;
				cb.basis_z[i] = cw_up[i] * u;
				cb.center_w[i] = center[i] - eye_origin[i];
				cb.head_eye_rel[i] = frame.head_position[i] - eye_origin[i];
			}
			cb.center_w[3] = backlight;
			cb.head_eye_rel[3] = t.ambient_light;
			std::memcpy(cb.vp0, vp.data() + 0, 16);
			std::memcpy(cb.vp1, vp.data() + 4, 16);
			std::memcpy(cb.vp2, vp.data() + 8, 16);
			std::memcpy(cb.vp3, vp.data() + 12, 16);

			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(gpu.deferred->Map(gpu.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
			std::memcpy(mapped.pData, &cb, sizeof(cb));
			gpu.deferred->Unmap(gpu.cb.Get(), 0);

			D3D11_VIEWPORT viewport{0.f, 0.f, float(event.width), float(event.height), 0.f, 1.f};
			gpu.deferred->RSSetViewports(1, &viewport);
			gpu.deferred->RSSetState(gpu.raster.Get());
			gpu.deferred->OMSetRenderTargets(1, &target, use_depth ? event.scene_depth : nullptr);
			gpu.deferred->OMSetDepthStencilState(use_depth ? gpu.depth_on.Get() : gpu.depth_off.Get(), 0);
			gpu.deferred->OMSetBlendState(gpu.blend.Get(), nullptr, UINT_MAX);

			const UINT stride = sizeof(cuff_vertex);
			const UINT offset = 0;
			auto* vb = gpu.vb.Get();
			gpu.deferred->IASetInputLayout(gpu.layout.Get());
			gpu.deferred->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
			gpu.deferred->IASetIndexBuffer(gpu.ib.Get(), DXGI_FORMAT_R16_UINT, 0);
			gpu.deferred->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

			auto* cb_ptr = gpu.cb.Get();
			auto* srv_ptr = gpu.srv.Get();
			auto* samp_ptr = gpu.sampler.Get();
			gpu.deferred->VSSetShader(gpu.vs.Get(), nullptr, 0);
			gpu.deferred->VSSetConstantBuffers(0, 1, &cb_ptr);
			gpu.deferred->PSSetShader(gpu.ps.Get(), nullptr, 0);
			gpu.deferred->PSSetConstantBuffers(0, 1, &cb_ptr);
			gpu.deferred->PSSetShaderResources(0, 1, &srv_ptr);
			gpu.deferred->PSSetSamplers(0, 1, &samp_ptr);

			gpu.deferred->DrawIndexed(gpu.index_count, 0, 0);

			Microsoft::WRL::ComPtr<ID3D11CommandList> commands;
			if (FAILED(gpu.deferred->FinishCommandList(FALSE, &commands))) return;
			if (!native_conversion_command_list::mark(commands.Get())) return;
			context->ExecuteCommandList(commands.Get(), TRUE);
		}
	}

	inline void publish_forearm(int hand, const std::array<float, 3>& elbow,
		const std::array<float, 3>& wrist, const std::array<float, 3>& palm_n,
		std::uint64_t reference_generation) noexcept
	{
		if (hand < 0 || hand > 1) return;
		for (float f : elbow) if (!std::isfinite(f)) return;
		for (float f : wrist) if (!std::isfinite(f)) return;
		for (float f : palm_n) if (!std::isfinite(f)) return;
		const std::lock_guard lock(detail::forearm_mutex);
		detail::forearms[hand] = {true, elbow, wrist, palm_n, reference_generation, GetTickCount64()};
	}

	inline void start()
	{
		if (detail::alive.exchange(true)) return;
		detail::enabled_dvar = dvars::register_bool("vr_wristDisplay", true, game::DVAR_FLAG_SAVED,
			"Diegetic tactical wrist computer on the inner non-dominant forearm");
		scheduler::loop(detail::sample, scheduler::pipeline::server, std::chrono::milliseconds(33));
		detail::registration = eye_composition::register_consumer(detail::compose, eye_composition::layer::wrist_display);
	}

	inline void stop() noexcept
	{
		detail::alive.store(false);
		detail::registration.reset();
	}
}
