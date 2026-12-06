// SPDX-License-Identifier: MPL-2.0
// docs/UEWorldAnchorConfig-rationale.md

#include "UEWorldAnchorConfig.h"

#include "CoreMinimal.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/PlayerStart.h"
#include "Misc/ConfigCacheIni.h"
#include "UEFrameConversion.h"
#include "UESessionRefusal.h"

#include <cstdio>
#include <vector>

namespace
{
	std::optional<std::string> readWorldKey(const TCHAR* key)
	{
		if (GConfig == nullptr)
			return std::nullopt;
		FString value;
		if (GConfig->GetString(TEXT("OGWorld"), key, value, GGameIni) || GConfig->GetString(TEXT("OGWorld"), key, value, GEngineIni))
			return std::string(TCHAR_TO_UTF8(*value.TrimStartAndEnd()));
		return std::nullopt;
	}

	const char* faultText(worldAnchorRange::AnchorFault fault)
	{
		switch (fault)
		{
		case worldAnchorRange::AnchorFault::None:
			return "none";
		case worldAnchorRange::AnchorFault::NotIntegerMetres:
			return "not-integer-metres";
		case worldAnchorRange::AnchorFault::NotChunkAligned:
			return "not-chunk-aligned";
		}
		return "unknown";
	}
}

const UEWorldAnchorSettings& ueWorldAnchor::configured()
{
	static const UEWorldAnchorSettings settings = settingsOf(readWorldKey(TEXT("Anchor")), readWorldKey(TEXT("AnchorRange")));
	return settings;
}

bool ueWorldAnchor::refuseAtStart(UWorld& world, bool isAuthority, const char*& noSessionReason)
{
	const UEWorldAnchorSettings& settings = configured();
	if (!settings.readable)
	{
		char value[96];
		std::snprintf(value, sizeof(value), "Anchor=%s;AnchorRange=%s", settings.anchorText.c_str(), settings.rangeText.c_str());
		ueSessionRefusal::refuse("ini=[OGWorld]", value, "bad-anchor-unreadable");
		noSessionReason = "bad-anchor-unreadable";
		return true;
	}
	if (settings.fault != worldAnchorRange::AnchorFault::None)
	{
		char value[96];
		std::snprintf(value, sizeof(value), "(%.3f,%.3f,%.3f)", settings.anchor.world.x, settings.anchor.world.y, settings.anchor.world.z);
		char reason[48];
		std::snprintf(reason, sizeof(reason), "bad-anchor-%s", faultText(settings.fault));
		ueSessionRefusal::refuse("ini=[OGWorld]Anchor", value, reason);
		noSessionReason = "bad-anchor";
		return true;
	}

	std::vector<glm::dvec3> spawnPoints;
	std::vector<FString> spawnNames;
	for (TActorIterator<APlayerStart> it(&world); it; ++it)
	{
		spawnPoints.push_back(ueFrame::vectorToSimD((*it)->GetActorLocation()));
		spawnNames.push_back((*it)->GetName());
	}
	if (const std::optional<std::size_t> beyond = worldAnchorRange::firstBeyond(settings.anchor, spawnPoints, settings.rangeMetres))
	{
		char subject[96];
		std::snprintf(subject, sizeof(subject), "spawn=%s", TCHAR_TO_UTF8(*spawnNames[*beyond]));
		char value[64];
		std::snprintf(value, sizeof(value), "distance=%.3f,limit=%.3f",
			worldAnchorRange::distance(settings.anchor.toSim(spawnPoints[*beyond])), settings.rangeMetres);
		ueSessionRefusal::refuse(subject, value, "beyond-anchor-range");
		noSessionReason = "beyond-anchor-range";
		return true;
	}

	if (settings.anchor.world != glm::dvec3(0.0))
	{
		UE_LOG(LogOGSimHost, Warning, TEXT("[Anchor] world=(%.3f,%.3f,%.3f) role=%s range=%.3f"), settings.anchor.world.x,
			settings.anchor.world.y, settings.anchor.world.z, isAuthority ? TEXT("authority") : TEXT("client"), settings.rangeMetres);
	}
	return false;
}
