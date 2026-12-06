// SPDX-License-Identifier: MPL-2.0
// docs/UEWorldAnchorConfig-rationale.md

#pragma once

#include "OGSimulation/WorldAnchor.h"
#include "OGSimulation/WorldAnchorRange.h"
#include "glm/vec3.hpp"

#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>

class UWorld;

struct UEWorldAnchorSettings
{
	WorldAnchor                   anchor;
	double                        rangeMetres = static_cast<double>(worldAnchorRange::kDefaultRangeMetres);
	bool                          readable = true;
	worldAnchorRange::AnchorFault fault = worldAnchorRange::AnchorFault::None;
	std::string                   anchorText;
	std::string                   rangeText;

	bool valid() const { return readable && fault == worldAnchorRange::AnchorFault::None; }
};

namespace ueWorldAnchor
{
	inline constexpr double kChunkMetres = 64.0;
	inline constexpr double kLatticeOriginX = 0.0;
	inline constexpr double kLatticeOriginZ = 0.0;

	inline std::optional<double> parseNumber(std::string_view text)
	{
		while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
			text.remove_prefix(1);
		while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
			text.remove_suffix(1);
		if (text.empty())
			return std::nullopt;
		const std::string owned(text);
		char* end = nullptr;
		const double value = std::strtod(owned.c_str(), &end);
		if (end != owned.c_str() + owned.size() || !std::isfinite(value))
			return std::nullopt;
		return value;
	}

	inline double canonicalZero(double value)
	{
		return value == 0.0 ? 0.0 : value;
	}

	inline std::optional<glm::dvec3> parseAnchor(std::string_view text)
	{
		glm::dvec3 out(0.0);
		for (int axis = 0; axis < 3; ++axis)
		{
			const std::size_t separator = axis < 2 ? text.find_first_of(",;") : std::string_view::npos;
			if (axis < 2 && separator == std::string_view::npos)
				return std::nullopt;
			const std::optional<double> value = parseNumber(text.substr(0, separator));
			if (!value.has_value())
				return std::nullopt;
			out[axis] = *value;
			text = axis < 2 ? text.substr(separator + 1) : std::string_view();
		}
		return out;
	}

	inline UEWorldAnchorSettings settingsOf(const std::optional<std::string>& anchorText, const std::optional<std::string>& rangeText)
	{
		UEWorldAnchorSettings settings;
		if (anchorText.has_value())
		{
			settings.anchorText = *anchorText;
			const std::optional<glm::dvec3> anchor = parseAnchor(*anchorText);
			if (anchor.has_value())
				settings.anchor.world = glm::dvec3(canonicalZero(anchor->x), canonicalZero(anchor->y), canonicalZero(anchor->z));
			else
				settings.readable = false;
		}
		if (rangeText.has_value())
		{
			settings.rangeText = *rangeText;
			const std::optional<double> range = parseNumber(*rangeText);
			if (!range.has_value() || *range < 0.0)
				settings.readable = false;
			else if (*range != 0.0)
				settings.rangeMetres = *range;
		}
		if (settings.readable)
			settings.fault = worldAnchorRange::checkAnchor(settings.anchor.world, kLatticeOriginX, kLatticeOriginZ, kChunkMetres);
		return settings;
	}

	OGSIMULATIONUNREAL_API const UEWorldAnchorSettings& configured();
	OGSIMULATIONUNREAL_API bool refuseAtStart(UWorld& world, bool isAuthority, const char*& noSessionReason);

	inline const WorldAnchor& anchor()
	{
		static const WorldAnchor zero;
		const UEWorldAnchorSettings& settings = configured();
		return settings.valid() ? settings.anchor : zero;
	}
} // namespace ueWorldAnchor
