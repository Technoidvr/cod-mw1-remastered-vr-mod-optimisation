#pragma once
#include <cstdint>
#include <string>

namespace vr::gameplay::first_person_mesh_size
{
	struct scale_spec
	{
		float model{1.f};
		float hand{1.f};
		std::uint16_t hand_begin{0};
		std::uint16_t hand_end{0};
		[[nodiscard]] bool active() const noexcept { return model != 1.f || hand != 1.f; }
		[[nodiscard]] float for_bone_base(unsigned bone_base) const noexcept
		{
			if (hand != 1.f && bone_base >= hand_begin && bone_base < hand_end)
				return model * hand;
			return model;
		}
	};
	void publish(const void* object, const void* matrices, std::uint32_t epoch, float size) noexcept;
	void publish(const void* object, const void* matrices, std::uint32_t epoch, scale_spec size) noexcept;
	scale_spec for_object(const void* object) noexcept;
	enum class packet_data { all, inverse_bind, surface };
	// SkinSceneDObj still owns this local packet. Replace copied geometry and
	// inverse bind data before native rigid/CPU/GPU skin work is published.
	bool prepare_packet(void* packet, scale_spec size, packet_data data=packet_data::all);
	void clear_after_drain() noexcept;
	std::string status();
}
