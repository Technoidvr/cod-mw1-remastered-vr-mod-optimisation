#pragma once

#include "dxbc_checksum.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace vr::dxbc_stereo_patcher
{
	namespace detail
	{
		constexpr std::uint32_t fourcc(const char a, const char b, const char c, const char d) noexcept
		{
			return static_cast<std::uint32_t>(static_cast<std::uint8_t>(a)) |
				(static_cast<std::uint32_t>(static_cast<std::uint8_t>(b)) << 8u) |
				(static_cast<std::uint32_t>(static_cast<std::uint8_t>(c)) << 16u) |
				(static_cast<std::uint32_t>(static_cast<std::uint8_t>(d)) << 24u);
		}

		constexpr std::uint32_t tag_dxbc = fourcc('D', 'X', 'B', 'C');
		constexpr std::uint32_t tag_isgn = fourcc('I', 'S', 'G', 'N');
		constexpr std::uint32_t tag_osgn = fourcc('O', 'S', 'G', 'N');
		constexpr std::uint32_t tag_shex = fourcc('S', 'H', 'E', 'X');
		constexpr std::uint32_t tag_isg1 = fourcc('I', 'S', 'G', '1');
		constexpr std::uint32_t tag_osg1 = fourcc('O', 'S', 'G', '1');
		constexpr std::uint32_t tag_osg5 = fourcc('O', 'S', 'G', '5');

		constexpr std::uint32_t vs_sm50_version = 0x00010050u;

		// Standard D3D10/D3D11 SM5.0 opcodes
		constexpr std::uint32_t op_and = 0x01u;
		constexpr std::uint32_t op_dp4 = 0x11u;
		constexpr std::uint32_t op_else = 0x12u;
		constexpr std::uint32_t op_endif = 0x15u;
		constexpr std::uint32_t op_if = 0x1Fu;
		constexpr std::uint32_t op_customdata = 0x35u;
		constexpr std::uint32_t op_mov = 0x36u;
		constexpr std::uint32_t op_ret = 0x3Eu;
		constexpr std::uint32_t op_dcl_constant_buffer = 0x59u;
		constexpr std::uint32_t op_dcl_input = 0x5Fu;
		constexpr std::uint32_t op_dcl_input_sgv = 0x60u;
		constexpr std::uint32_t op_dcl_input_siv = 0x61u;
		constexpr std::uint32_t op_dcl_input_ps = 0x62u;
		constexpr std::uint32_t op_dcl_output = 0x65u;
		constexpr std::uint32_t op_dcl_output_siv = 0x67u;
		constexpr std::uint32_t op_dcl_temps = 0x68u;
		constexpr std::uint32_t op_dcl_global_flags = 0x6Au;

		constexpr std::uint32_t sv_position = 1u;
		constexpr std::uint32_t sv_rt_array_index = 4u;
		constexpr std::uint32_t sv_instance_id = 8u;
		constexpr std::uint32_t comp_uint32 = 1u;

		constexpr std::uint32_t stereo_cb_slot = 13u;
		constexpr std::uint32_t stereo_cb_size = 5u; // float4x4 clip0_to_clip1 + uint4 flags

		[[nodiscard]] inline std::uint32_t read_u32(const std::uint8_t* p) noexcept
		{
			std::uint32_t v{};
			std::memcpy(&v, p, sizeof(v));
			return v;
		}

		inline void write_u32(std::uint8_t* p, const std::uint32_t v) noexcept
		{
			std::memcpy(p, &v, sizeof(v));
		}

		inline void append_u32(std::vector<std::uint8_t>& out, const std::uint32_t v)
		{
			const auto off = out.size();
			out.resize(off + 4u);
			std::memcpy(out.data() + off, &v, sizeof(v));
		}

		[[nodiscard]] inline constexpr std::uint32_t make_opcode(
			const std::uint32_t op, const std::uint32_t len_dwords) noexcept
		{
			return (op & 0x7FFu) | ((len_dwords & 0x7Fu) << 24u);
		}

		[[nodiscard]] inline constexpr std::uint32_t op_temp_mask(const std::uint32_t mask) noexcept
		{
			// 4-comp, MASK mode, operand_type=TEMP(0), 1D IMM32
			return 2u | (0u << 2u) | ((mask & 0xFu) << 4u) | (0u << 12u) | (1u << 20u);
		}

		[[nodiscard]] inline constexpr std::uint32_t op_temp_swz(const std::uint32_t swz) noexcept
		{
			// 4-comp, SWIZZLE mode, operand_type=TEMP(0), 1D IMM32
			return 2u | (1u << 2u) | ((swz & 0xFFu) << 4u) | (0u << 12u) | (1u << 20u);
		}

		[[nodiscard]] inline constexpr std::uint32_t op_temp_sel1(const std::uint32_t comp) noexcept
		{
			// 4-comp, SELECT_1 mode, operand_type=TEMP(0), 1D IMM32
			return 2u | (2u << 2u) | ((comp & 0x3u) << 4u) | (0u << 12u) | (1u << 20u);
		}

		[[nodiscard]] inline constexpr std::uint32_t op_in_mask(const std::uint32_t mask) noexcept
		{
			return 2u | (0u << 2u) | ((mask & 0xFu) << 4u) | (1u << 12u) | (1u << 20u);
		}

		[[nodiscard]] inline constexpr std::uint32_t op_in_sel1(const std::uint32_t comp) noexcept
		{
			return 2u | (2u << 2u) | ((comp & 0x3u) << 4u) | (1u << 12u) | (1u << 20u);
		}

		[[nodiscard]] inline constexpr std::uint32_t op_out_mask(const std::uint32_t mask) noexcept
		{
			return 2u | (0u << 2u) | ((mask & 0xFu) << 4u) | (2u << 12u) | (1u << 20u);
		}

		[[nodiscard]] inline constexpr std::uint32_t op_imm32_scalar() noexcept
		{
			// 1-comp, MASK(0), operand_type=IMM32(4), 0D
			return 1u | (4u << 12u);
		}

		[[nodiscard]] inline constexpr std::uint32_t op_cb_swz(const std::uint32_t swz) noexcept
		{
			// 4-comp, SWIZZLE mode, operand_type=CB(8), 2D IMM32/IMM32
			return 2u | (1u << 2u) | ((swz & 0xFFu) << 4u) | (8u << 12u) | (2u << 20u);
		}

		[[nodiscard]] inline constexpr std::uint32_t op_cb_sel1(const std::uint32_t comp) noexcept
		{
			return 2u | (2u << 2u) | ((comp & 0x3u) << 4u) | (8u << 12u) | (2u << 20u);
		}

		[[nodiscard]] inline bool is_declaration_opcode(const std::uint32_t op) noexcept
		{
			return (op >= 0x58u && op <= 0x6Bu) || op == 0x8Eu || op == 0x8Fu || op == op_customdata;
		}

		[[nodiscard]] inline bool has_extended_token(const std::uint32_t tok) noexcept
		{
			return (tok & 0x80000000u) != 0u;
		}

		[[nodiscard]] inline std::uint32_t operand_index_dwords(const std::uint32_t op_tok) noexcept
		{
			const std::uint32_t dim = (op_tok >> 20u) & 0x3u;
			std::uint32_t count = 0;
			for (std::uint32_t i = 0; i < dim; ++i)
			{
				const std::uint32_t repr = (op_tok >> (22u + i * 3u)) & 0x7u;
				if (repr == 0u) // IMM32
					++count;
				else if (repr == 1u) // IMM64
					count += 2u;
				else
					return 0xFFFFu; // Relative/indirect index — skip patching safely.
			}
			return count;
		}

		struct sig_info
		{
			std::uint32_t element_count{};
			std::uint32_t max_reg{};
			bool has_any{};
			bool has_pos{};
			std::uint32_t pos_reg{};
			bool has_instance_id{};
			bool has_rt_index{};
		};

		[[nodiscard]] inline bool inspect_signature(const std::uint8_t* data, const std::uint32_t size, sig_info& out) noexcept
		{
			if (size < 8u) return false;
			out = {};
			out.element_count = read_u32(data);
			const std::uint32_t offset = read_u32(data + 4u);
			if (offset != 8u || 8u + out.element_count * 24u > size) return false;
			for (std::uint32_t i = 0; i < out.element_count; ++i)
			{
				const auto* e = data + 8u + i * 24u;
				const std::uint32_t sv = read_u32(e + 8u);
				const std::uint32_t reg = read_u32(e + 16u);
				if (!out.has_any || reg > out.max_reg) out.max_reg = reg;
				out.has_any = true;
				if (sv == sv_position) { out.has_pos = true; out.pos_reg = reg; }
				if (sv == sv_instance_id) out.has_instance_id = true;
				if (sv == sv_rt_array_index) out.has_rt_index = true;
			}
			return true;
		}

		[[nodiscard]] inline bool append_signature_element(
			const std::uint8_t* src, const std::uint32_t src_size,
			std::string_view semantic_name, const std::uint32_t sv_type,
			const std::uint32_t comp_type, const std::uint32_t reg,
			const std::uint8_t mask, const std::uint8_t rw_mask,
			std::vector<std::uint8_t>& dst)
		{
			if (src_size < 8u) return false;
			const std::uint32_t count = read_u32(src);
			const std::uint32_t off = read_u32(src + 4u);
			if (off != 8u || 8u + count * 24u > src_size) return false;

			const std::uint32_t old_entries_end = 8u + count * 24u;

			dst.clear();
			dst.reserve(src_size + 24u + semantic_name.size() + 5u);
			append_u32(dst, count + 1u);
			append_u32(dst, 8u);

			// Copy existing entries, shifting each name_offset by +24 bytes.
			for (std::uint32_t i = 0; i < count; ++i)
			{
				const auto* e = src + 8u + i * 24u;
				const std::uint32_t old_name_off = read_u32(e);
				if (old_name_off < old_entries_end || old_name_off >= src_size) return false;
				append_u32(dst, old_name_off + 24u);
				const auto pos = dst.size();
				dst.resize(pos + 20u);
				std::memcpy(dst.data() + pos, e + 4u, 20u);
			}

			// New entry points right after existing string table.
			const std::uint32_t new_name_off = src_size + 24u;
			append_u32(dst, new_name_off);
			append_u32(dst, 0u); // semantic index
			append_u32(dst, sv_type);
			append_u32(dst, comp_type);
			append_u32(dst, reg);
			dst.push_back(mask);
			dst.push_back(rw_mask);
			dst.push_back(0u);
			dst.push_back(0u);

			// Copy old string table + append new semantic name + pad to 4 bytes.
			dst.insert(dst.end(), src + old_entries_end, src + src_size);
			dst.insert(dst.end(), semantic_name.begin(), semantic_name.end());
			dst.push_back(0u);
			while ((dst.size() & 3u) != 0u) dst.push_back(0u);
			return true;
		}
	} // namespace detail

	struct patch_stats
	{
		bool ok{};
		const char* reject_reason{};
		std::uint32_t o_pos_reg{};
		std::uint32_t v_inst_reg{};
		std::uint32_t o_rt_reg{};
		std::uint32_t orig_temps{};
	};

	[[nodiscard]] inline bool patch_vertex_shader_for_stereo(
		const void* src_bytes, const std::size_t src_size,
		std::vector<std::uint8_t>& out_dxbc, patch_stats* stats = nullptr)
	{
		auto reject = [&](const char* why) noexcept -> bool
		{
			if (stats) { stats->ok = false; stats->reject_reason = why; }
			return false;
		};

		if (!src_bytes || src_size < 36u) return reject("too_small");
		const auto* bytes = static_cast<const std::uint8_t*>(src_bytes);
		if (detail::read_u32(bytes) != detail::tag_dxbc) return reject("bad_magic");
		const std::uint32_t declared_size = detail::read_u32(bytes + 24u);
		const std::uint32_t chunk_count = detail::read_u32(bytes + 28u);
		if (declared_size > src_size || chunk_count == 0u || chunk_count > 64u ||
			32u + chunk_count * 4u > declared_size)
			return reject("bad_header");

		struct chunk_ref
		{
			std::uint32_t tag{};
			const std::uint8_t* body{};
			std::uint32_t body_size{};
		};
		std::vector<chunk_ref> chunks;
		chunks.reserve(chunk_count);
		int isgn_idx = -1;
		int osgn_idx = -1;
		int shex_idx = -1;
		for (std::uint32_t i = 0; i < chunk_count; ++i)
		{
			const std::uint32_t off = detail::read_u32(bytes + 32u + i * 4u);
			if (off + 8u > declared_size) return reject("bad_chunk_offset");
			const std::uint32_t tag = detail::read_u32(bytes + off);
			const std::uint32_t len = detail::read_u32(bytes + off + 4u);
			if (off + 8u + len > declared_size) return reject("bad_chunk_size");
			if (tag == detail::tag_isg1 || tag == detail::tag_osg1 || tag == detail::tag_osg5)
				return reject("unsupported_sig_chunk");
			if (tag == detail::tag_isgn) isgn_idx = static_cast<int>(i);
			else if (tag == detail::tag_osgn) osgn_idx = static_cast<int>(i);
			else if (tag == detail::tag_shex) shex_idx = static_cast<int>(i);
			chunks.push_back({tag, bytes + off + 8u, len});
		}
		if (isgn_idx < 0 || osgn_idx < 0 || shex_idx < 0) return reject("missing_chunk");

		detail::sig_info isig{};
		detail::sig_info osig{};
		if (!detail::inspect_signature(chunks[isgn_idx].body, chunks[isgn_idx].body_size, isig))
			return reject("bad_isgn");
		if (!detail::inspect_signature(chunks[osgn_idx].body, chunks[osgn_idx].body_size, osig))
			return reject("bad_osgn");
		if (!osig.has_pos) return reject("no_position_output");
		if (isig.has_instance_id) return reject("already_uses_instance_id");
		if (osig.has_rt_index) return reject("already_uses_rt_index");

		const std::uint32_t v_inst_reg = isig.has_any ? (isig.max_reg + 1u) : 0u;
		const std::uint32_t o_rt_reg = osig.has_any ? (osig.max_reg + 1u) : 0u;
		if (v_inst_reg >= 32u || o_rt_reg >= 32u) return reject("no_free_io_reg");

		const auto& shex = chunks[shex_idx];
		if (shex.body_size < 8u || (shex.body_size & 3u) != 0u) return reject("bad_shex");
		const std::uint32_t dword_count = shex.body_size / 4u;
		std::vector<std::uint32_t> tokens(dword_count);
		std::memcpy(tokens.data(), shex.body, shex.body_size);
		if (tokens[0] != detail::vs_sm50_version) return reject("not_vs_sm50");
		if (tokens[1] != dword_count) return reject("shex_len_mismatch");

		// First pass over SHEX: verify cb13 free, no SV_InstanceID, find dcl_temps & declaration end.
		std::uint32_t pos = 2u;
		std::uint32_t decl_end = 2u;
		int dcl_temps_pos = -1;
		std::uint32_t orig_temps = 0u;
		bool in_decls = true;
		while (pos < dword_count)
		{
			const std::uint32_t tok = tokens[pos];
			const std::uint32_t op = tok & 0x7FFu;
			std::uint32_t len = (tok >> 24u) & 0x7Fu;
			if (op == detail::op_customdata)
			{
				if (pos + 1u >= dword_count) return reject("bad_customdata");
				len = tokens[pos + 1u];
			}
			if (len == 0u || pos + len > dword_count) return reject("bad_instr_len");

			if (in_decls && detail::is_declaration_opcode(op))
			{
				if (op == detail::op_dcl_constant_buffer && len >= 4u)
				{
					if (tokens[pos + 2u] == detail::stereo_cb_slot)
						return reject("cb13_in_use");
				}
				else if ((op == detail::op_dcl_input_sgv || op == detail::op_dcl_input_siv) && len >= 4u)
				{
					if (tokens[pos + len - 1u] == detail::sv_instance_id)
						return reject("sv_instance_id_declared");
				}
				else if (op == detail::op_dcl_temps && len == 2u)
				{
					dcl_temps_pos = static_cast<int>(pos);
					orig_temps = tokens[pos + 1u];
				}
				decl_end = pos + len;
			}
			else
			{
				in_decls = false;
			}
			pos += len;
		}
		if (orig_temps + 3u > 4096u) return reject("too_many_temps");

		const std::uint32_t r_tmp0 = orig_temps;
		const std::uint32_t r_tmp1 = orig_temps + 1u;
		const std::uint32_t r_pos = orig_temps + 2u;

		// Build new SHEX token stream.
		std::vector<std::uint32_t> new_shex;
		new_shex.reserve(dword_count + 96u);
		new_shex.push_back(tokens[0]);
		new_shex.push_back(0u); // patched below

		// Emit declarations; bump dcl_temps by +3 if present, otherwise emit it at decl_end.
		pos = 2u;
		while (pos < decl_end)
		{
			const std::uint32_t tok = tokens[pos];
			const std::uint32_t op = tok & 0x7FFu;
			const std::uint32_t len = (op == detail::op_customdata) ? tokens[pos + 1u] : ((tok >> 24u) & 0x7Fu);
			if (static_cast<int>(pos) == dcl_temps_pos)
			{
				new_shex.push_back(tok);
				new_shex.push_back(orig_temps + 3u);
			}
			else
			{
				new_shex.insert(new_shex.end(), tokens.begin() + pos, tokens.begin() + pos + len);
			}
			pos += len;
		}

		// Inject stereo declarations right after existing declarations.
		new_shex.push_back(detail::make_opcode(detail::op_dcl_constant_buffer, 4u));
		new_shex.push_back(detail::op_cb_swz(0xE4u));
		new_shex.push_back(detail::stereo_cb_slot);
		new_shex.push_back(detail::stereo_cb_size);

		new_shex.push_back(detail::make_opcode(detail::op_dcl_input_sgv, 4u));
		new_shex.push_back(detail::op_in_mask(0x1u));
		new_shex.push_back(v_inst_reg);
		new_shex.push_back(detail::sv_instance_id);

		new_shex.push_back(detail::make_opcode(detail::op_dcl_output_siv, 4u));
		new_shex.push_back(detail::op_out_mask(0x1u));
		new_shex.push_back(o_rt_reg);
		new_shex.push_back(detail::sv_rt_array_index);

		if (dcl_temps_pos < 0)
		{
			new_shex.push_back(detail::make_opcode(detail::op_dcl_temps, 2u));
			new_shex.push_back(3u);
		}

		// Second pass over instruction body:
		//  - Redirect writes targeting o[o_pos_reg] to r[r_pos]
		//  - Reject if any instruction reads o[o_pos_reg] or uses non-IMM32 indexing on o[o_pos_reg]
		//  - Inject clip-space reprojection epilogue before every `ret`
		bool saw_ret = false;
		while (pos < dword_count)
		{
			const std::uint32_t tok = tokens[pos];
			const std::uint32_t op = tok & 0x7FFu;
			const std::uint32_t len = (op == detail::op_customdata) ? tokens[pos + 1u] : ((tok >> 24u) & 0x7Fu);

			if (op == detail::op_ret && len == 1u)
			{
				saw_ret = true;
				// and rTmp0.x, vInst.x, l(1)
				new_shex.push_back(detail::make_opcode(detail::op_and, 7u));
				new_shex.push_back(detail::op_temp_mask(0x1u));
				new_shex.push_back(r_tmp0);
				new_shex.push_back(detail::op_in_sel1(0u));
				new_shex.push_back(v_inst_reg);
				new_shex.push_back(detail::op_imm32_scalar());
				new_shex.push_back(1u);

				// and rTmp0.y, rTmp0.x, cb13[4].x
				new_shex.push_back(detail::make_opcode(detail::op_and, 8u));
				new_shex.push_back(detail::op_temp_mask(0x2u));
				new_shex.push_back(r_tmp0);
				new_shex.push_back(detail::op_temp_sel1(0u));
				new_shex.push_back(r_tmp0);
				new_shex.push_back(detail::op_cb_sel1(0u));
				new_shex.push_back(detail::stereo_cb_slot);
				new_shex.push_back(4u);

				// if_nz rTmp0.y
				new_shex.push_back(detail::make_opcode(detail::op_if, 3u) | (1u << 18u));
				new_shex.push_back(detail::op_temp_sel1(1u));
				new_shex.push_back(r_tmp0);

				// dp4 rTmp1.{x,y,z,w}, rPos.xyzw, cb13[row].xyzw
				for (std::uint32_t row = 0u; row < 4u; ++row)
				{
					new_shex.push_back(detail::make_opcode(detail::op_dp4, 8u));
					new_shex.push_back(detail::op_temp_mask(1u << row));
					new_shex.push_back(r_tmp1);
					new_shex.push_back(detail::op_temp_swz(0xE4u));
					new_shex.push_back(r_pos);
					new_shex.push_back(detail::op_cb_swz(0xE4u));
					new_shex.push_back(detail::stereo_cb_slot);
					new_shex.push_back(row);
				}

				// mov oPos.xyzw, rTmp1.xyzw
				new_shex.push_back(detail::make_opcode(detail::op_mov, 5u));
				new_shex.push_back(detail::op_out_mask(0xFu));
				new_shex.push_back(osig.pos_reg);
				new_shex.push_back(detail::op_temp_swz(0xE4u));
				new_shex.push_back(r_tmp1);

				// else
				new_shex.push_back(detail::make_opcode(detail::op_else, 1u));

				// mov oPos.xyzw, rPos.xyzw
				new_shex.push_back(detail::make_opcode(detail::op_mov, 5u));
				new_shex.push_back(detail::op_out_mask(0xFu));
				new_shex.push_back(osig.pos_reg);
				new_shex.push_back(detail::op_temp_swz(0xE4u));
				new_shex.push_back(r_pos);

				// endif
				new_shex.push_back(detail::make_opcode(detail::op_endif, 1u));

				// mov oRT.x, rTmp0.x
				new_shex.push_back(detail::make_opcode(detail::op_mov, 5u));
				new_shex.push_back(detail::op_out_mask(0x1u));
				new_shex.push_back(o_rt_reg);
				new_shex.push_back(detail::op_temp_sel1(0u));
				new_shex.push_back(r_tmp0);

				// ret
				new_shex.push_back(tok);
				pos += len;
				continue;
			}

			// Copy instruction and redirect any OUTPUT[pos_reg] operand to TEMP[r_pos].
			const auto instr_out_start = new_shex.size();
			new_shex.insert(new_shex.end(), tokens.begin() + pos, tokens.begin() + pos + len);

			if (op != detail::op_customdata && len >= 3u)
			{
				std::uint32_t cur = 1u;
				if (detail::has_extended_token(tok))
				{
					while (cur < len && detail::has_extended_token(tokens[pos + cur])) ++cur;
					++cur;
				}
				if (cur < len)
				{
					const std::uint32_t op0 = new_shex[instr_out_start + cur];
					std::uint32_t op0_ext = 0u;
					if (detail::has_extended_token(op0))
					{
						std::uint32_t ec = cur + 1u;
						while (ec < len && detail::has_extended_token(new_shex[instr_out_start + ec])) ++ec;
						op0_ext = (ec + 1u) - (cur + 1u);
					}
					const std::uint32_t op0_type = (op0 >> 12u) & 0xFFu;
					const std::uint32_t idx_words = detail::operand_index_dwords(op0);
					if (op0_type == 2u /* OUTPUT */ && idx_words == 1u && cur + 1u + op0_ext < len)
					{
						const std::uint32_t reg_idx = new_shex[instr_out_start + cur + 1u + op0_ext];
						if (reg_idx == osig.pos_reg)
						{
							new_shex[instr_out_start + cur] = op0 & ~(0xFFu << 12u); // type = TEMP(0)
							new_shex[instr_out_start + cur + 1u + op0_ext] = r_pos;
						}
					}
				}
			}

			pos += len;
		}
		if (!saw_ret) return reject("no_ret");
		new_shex[1] = static_cast<std::uint32_t>(new_shex.size());

		// Build new ISGN & OSGN chunks.
		std::vector<std::uint8_t> new_isgn;
		std::vector<std::uint8_t> new_osgn;
		if (!detail::append_signature_element(
			chunks[isgn_idx].body, chunks[isgn_idx].body_size,
			"SV_InstanceID", detail::sv_instance_id, detail::comp_uint32,
			v_inst_reg, 0x1u, 0x1u, new_isgn))
			return reject("isgn_build_failed");
		if (!detail::append_signature_element(
			chunks[osgn_idx].body, chunks[osgn_idx].body_size,
			"SV_RenderTargetArrayIndex", detail::sv_rt_array_index, detail::comp_uint32,
			o_rt_reg, 0x1u, 0xEu, new_osgn))
			return reject("osgn_build_failed");

		// Assemble final DXBC container.
		out_dxbc.clear();
		out_dxbc.resize(32u + chunk_count * 4u, 0u);
		detail::write_u32(out_dxbc.data() + 0u, detail::tag_dxbc);
		detail::write_u32(out_dxbc.data() + 20u, 1u); // version
		detail::write_u32(out_dxbc.data() + 28u, chunk_count);

		for (std::uint32_t i = 0; i < chunk_count; ++i)
		{
			const std::uint32_t chunk_off = static_cast<std::uint32_t>(out_dxbc.size());
			detail::write_u32(out_dxbc.data() + 32u + i * 4u, chunk_off);
			detail::append_u32(out_dxbc, chunks[i].tag);
			if (static_cast<int>(i) == isgn_idx)
			{
				detail::append_u32(out_dxbc, static_cast<std::uint32_t>(new_isgn.size()));
				out_dxbc.insert(out_dxbc.end(), new_isgn.begin(), new_isgn.end());
			}
			else if (static_cast<int>(i) == osgn_idx)
			{
				detail::append_u32(out_dxbc, static_cast<std::uint32_t>(new_osgn.size()));
				out_dxbc.insert(out_dxbc.end(), new_osgn.begin(), new_osgn.end());
			}
			else if (static_cast<int>(i) == shex_idx)
			{
				const std::uint32_t byte_len = static_cast<std::uint32_t>(new_shex.size() * 4u);
				detail::append_u32(out_dxbc, byte_len);
				const auto dst_pos = out_dxbc.size();
				out_dxbc.resize(dst_pos + byte_len);
				std::memcpy(out_dxbc.data() + dst_pos, new_shex.data(), byte_len);
			}
			else
			{
				detail::append_u32(out_dxbc, chunks[i].body_size);
				out_dxbc.insert(out_dxbc.end(), chunks[i].body, chunks[i].body + chunks[i].body_size);
			}
		}

		detail::write_u32(out_dxbc.data() + 24u, static_cast<std::uint32_t>(out_dxbc.size()));
		if (!vr::dxbc_checksum::ensure_valid(out_dxbc.data(), out_dxbc.size()))
			return reject("checksum_failed");

		if (stats)
		{
			stats->ok = true;
			stats->reject_reason = nullptr;
			stats->o_pos_reg = osig.pos_reg;
			stats->v_inst_reg = v_inst_reg;
			stats->o_rt_reg = o_rt_reg;
			stats->orig_temps = orig_temps;
		}
		return true;
	}
} // namespace vr::dxbc_stereo_patcher
