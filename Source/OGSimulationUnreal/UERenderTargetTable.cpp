// SPDX-License-Identifier: MPL-2.0
// docs/UERenderTargetTable-rationale.md · docs/UERenderTargetTable-guards.md

#include "UERenderTargetTable.h"

#include "Components/PrimitiveComponent.h"
#include "Components/SceneComponent.h"
#include "GameFramework/Actor.h"
#include "UEFrameConversion.h"
#include "UEWorldAnchorConfig.h"

namespace
{
	glm::dvec3 lengthOf(const FVector& centimetres)
	{
		return ueFrame::positionToSimD(centimetres, ueWorldAnchor::anchor());
	}
}

float UERenderTargetTable::lengthFromCentimetres(float centimetres)
{
	return static_cast<float>(static_cast<double>(centimetres) / kCentimetresPerLength);
}

void UERenderTargetTable::registerTarget(uint32_t id, AActor* actor, const USceneComponent* expectedRoot, bool runsPrediction)
{
	m_targets.Add(id, Target{ actor, actor != nullptr ? std::string(TCHAR_TO_UTF8(*actor->GetName())) : std::string() });
	if (actor == nullptr)
		return;

#if !UE_BUILD_SHIPPING
	checkf(actor->GetRootComponent() == expectedRoot,
		TEXT("UERenderTargetTable::registerTarget: id=%u's root component (%s) is not the component the game names as its ")
		TEXT("render root (%s). The render apply moves the actor's root and the render checks read its translation, while ")
		TEXT("the engine-hosted render path moved the actor and read that component. Name the actor's root component as ")
		TEXT("its render root, or make the named component the root."),
		id, actor->GetRootComponent() != nullptr ? *actor->GetRootComponent()->GetName() : TEXT("none"),
		expectedRoot != nullptr ? *expectedRoot->GetName() : TEXT("none"));
#endif

	UPrimitiveComponent* const root = Cast<UPrimitiveComponent>(actor->GetRootComponent());
	checkf(root != nullptr,
		TEXT("UERenderTargetTable::registerTarget: id=%u's root component is not a primitive component, so the ")
		TEXT("registration cannot switch its physics simulation off."), id);
	root->SetSimulatePhysics(false);

	TArray<UPrimitiveComponent*> primitives;
	actor->GetComponents<UPrimitiveComponent>(primitives);
	FString simulating;
	for (const UPrimitiveComponent* primitive : primitives)
	{
		if (primitive->IsSimulatingPhysics())
			simulating += (simulating.IsEmpty() ? TEXT("") : TEXT(",")) + primitive->GetName();
	}
	UE_LOG(LogOGSimHost, Log,
		TEXT("[SimHost.RenderTarget] role=%s id=%u capsuleSimulatesPhysics=%d simulatingComponents=[%s]"),
		runsPrediction ? TEXT("Client") : TEXT("Authority"), id, root->IsSimulatingPhysics() ? 1 : 0,
		*simulating);
}

void UERenderTargetTable::unregisterTarget(uint32_t id)
{
	m_targets.Remove(id);
}

std::optional<glm::dvec3> UERenderTargetTable::applyRootPose(uint32_t id, const glm::vec3& position,
	const std::optional<glm::quat>& rotation)
{
	AActor* const actor = actorOf(id);
	if (actor == nullptr)
		return std::nullopt;

	const FVector location = ueFrame::positionToUe(position, ueWorldAnchor::anchor());
	const FQuat actorRotation = rotation.has_value() ? ueFrame::rotationToUe(*rotation) : actor->GetActorQuat();
	// ⛔G-01  docs/UERenderTargetTable-guards.md
	actor->SetActorLocationAndRotation(location, actorRotation, /*bSweep*/ false, /*OutSweepHitResult*/ nullptr,
		ETeleportType::TeleportPhysics);
	m_presented.push_back(worldAnchorRange::CountedBody{ id, position });
	return lengthOf(actor->GetActorLocation());
}

std::optional<glm::dvec3> UERenderTargetTable::readAnchor(uint32_t id) const
{
	const AActor* const actor = actorOf(id);
	if (actor == nullptr || actor->GetRootComponent() == nullptr)
		return std::nullopt;
	return lengthOf(actor->GetRootComponent()->GetComponentTransform().GetTranslation());
}

void UERenderTargetTable::finishPresent()
{
	if (m_presented.empty())
		return;
	if (!m_range.has_value())
		m_range.emplace(ueWorldAnchor::configured().rangeMetres);
	for (const worldAnchorRange::RangeCrossing& crossing : m_range->frame(m_presented))
	{
		UE_LOG(LogOGSimHost, Warning, TEXT("[Anchor.Range] simId=%u distance=%.3f limit=%.3f frame=%llu"), crossing.simId,
			crossing.distance, m_range->limitMetres(), static_cast<unsigned long long>(GFrameCounter));
	}
	m_presented.clear();
}

const char* UERenderTargetTable::name(uint32_t id) const
{
	const Target* const target = m_targets.Find(id);
	return target != nullptr ? target->name.c_str() : "";
}

AActor* UERenderTargetTable::actorOf(uint32_t id) const
{
	const Target* const target = m_targets.Find(id);
	return target != nullptr ? target->actor.Get() : nullptr;
}
