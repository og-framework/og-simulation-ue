// SPDX-License-Identifier: MPL-2.0
// docs/UEStaticGeometryImporter-rationale.md · docs/UEStaticGeometryImporter-guards.md

#include "UEStaticGeometryImporter.h"

#include <algorithm>
#include <cstddef>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "Chaos/Convex.h"
#include "Chaos/TriangleMeshImplicitObject.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/PrimitiveComponent.h"
#include "Components/SkinnedMeshComponent.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "OGSimulation/StaticWorldChecksum.h"
#include "PhysicalMaterials/PhysicalMaterial.h"
#include "PhysicsEngine/BodySetup.h"
#include "PhysicsEngine/TaperedCapsuleElem.h"
#include "PhysicsSettingsCore.h"
#include "UEFrameConversion.h"
#include "UEWorldAnchorConfig.h"

DEFINE_LOG_CATEGORY(LogOGStaticImport);

namespace
{
	constexpr uint32_t kCategoryBitCount = 32;

	void hashText(staticWorldHash::Fnv1a64& hash, const FString& value)
	{
		const FTCHARToUTF8 utf8(*value);
		hash.text(std::string_view(utf8.Get(), static_cast<std::size_t>(utf8.Length())));
	}

	uint64_t stableKeyFor(const FString& actorPath, const FString& componentName, uint32_t instanceIndex, uint32_t elementIndex)
	{
		staticWorldHash::Fnv1a64 hash;
		hashText(hash, actorPath);
		hashText(hash, componentName);
		hash.u32(instanceIndex);
		hash.u32(elementIndex);
		return hash.state;
	}

	template <typename>
	inline constexpr bool kAlwaysFalse = false;

	struct ShapeType
	{
		const TCHAR* name = nullptr;
		bool imported = false;
	};

	template <typename Shape>
	constexpr ShapeType shapeTypeOf()
	{
		if constexpr (std::is_same_v<Shape, StaticBox>) { return { TEXT("box"), true }; }
		else if constexpr (std::is_same_v<Shape, StaticSphere>) { return { TEXT("sphere"), true }; }
		else if constexpr (std::is_same_v<Shape, StaticCapsule>) { return { TEXT("capsule"), true }; }
		else if constexpr (std::is_same_v<Shape, StaticConvexHull>) { return { TEXT("convex"), true }; }
		else if constexpr (std::is_same_v<Shape, StaticTriangleMesh>) { return { TEXT("trimesh"), true }; }
		else if constexpr (std::is_same_v<Shape, StaticHeightField>) { return { TEXT("heightfield"), false }; }
		else
		{
			static_assert(kAlwaysFalse<Shape>, "UEStaticGeometryImporter: a new StaticShape alternative needs a log name and an import path");
			return {};
		}
	}

	template <std::size_t... Index>
	constexpr std::array<ShapeType, sizeof...(Index)> makeShapeTypes(std::index_sequence<Index...>)
	{
		return { shapeTypeOf<std::variant_alternative_t<Index, StaticShape>>()... };
	}

	constexpr std::array<ShapeType, kStaticShapeTypeCount> kShapeTypes =
		makeShapeTypes(std::make_index_sequence<kStaticShapeTypeCount>{});

	static_assert(!kShapeTypes[kStaticShapeIndex<StaticHeightField>].imported,
		"UEStaticGeometryImporter: Unreal emits no StaticHeightField (landscape stays counted as unsupported), so its count is left out of the import report line");

	bool isLandscapeCollision(const UPrimitiveComponent& primitive)
	{
		static const FName landscapeCollisionClass(TEXT("LandscapeHeightfieldCollisionComponent"));
		for (const UClass* cls = primitive.GetClass(); cls != nullptr; cls = cls->GetSuperClass())
		{
			if (cls->GetFName() == landscapeCollisionClass)
			{
				return true;
			}
		}
		return false;
	}

	bool isUniform(const FVector& scale)
	{
		const FVector absScale = scale.GetAbs();
		return FMath::IsNearlyEqual(absScale.X, absScale.Y) && FMath::IsNearlyEqual(absScale.Y, absScale.Z);
	}

	FVector convexNetScale(const FVector& scale)
	{
		FVector net = scale;
		for (int32 axis = 0; axis < 3; ++axis)
		{
			if (FMath::Abs(net[axis]) < UE_KINDA_SMALL_NUMBER)
			{
				net[axis] = UE_KINDA_SMALL_NUMBER;
			}
		}
		return net;
	}

	glm::vec3 scaledPoint(const FVector& point, const FVector& scale)
	{
		return ueFrame::vectorToSim(FVector(point.X * scale.X, point.Y * scale.Y, point.Z * scale.Z));
	}

	struct ComponentContext
	{
		const FString& actorPath;
		FString componentName;
		ECollisionEnabled::Type componentCollision = ECollisionEnabled::NoCollision;
		CollisionCategories categories;
		CollisionCategories blockingCategories;
		float friction = 0.f;
		float restitution = 0.f;
		bool reportedNonUniform = false;
	};

	struct WorldImport
	{
		const std::vector<UEStaticCategoryChannel>& categoryChannels;
		const std::array<CollisionCategories, ECollisionChannel::ECC_MAX>& channelToCategory;
		UEStaticImportReport& report;
		std::vector<StaticShapeDescriptor>& shapes;
		std::vector<uint8_t>& physicsOnly;
		const WorldAnchor& anchor;

		void emit(ComponentContext& component, StaticShape shape, const FTransform& shapeToBody, const FTransform& bodyToWorld,
			ECollisionEnabled::Type elementCollision, uint32_t instanceIndex, uint32_t elementIndex)
		{
			const ECollisionEnabled::Type collision = CollisionEnabledIntersection(component.componentCollision, elementCollision);
			if (collision == ECollisionEnabled::NoCollision)
			{
				++report.elementsCollisionDisabled;
				return;
			}
			if (component.categories.bits == 0)
			{
				++report.elementsUnmappedObjectType;
				return;
			}
			const bool isPhysicsOnly = !CollisionEnabledHasQuery(collision);
			if (isPhysicsOnly)
			{
				++report.elementsPhysicsOnly;
			}

			StaticShapeDescriptor descriptor;
			descriptor.shape = std::move(shape);
			descriptor.localToWorld = ueFrame::transformToSim(shapeToBody * bodyToWorld, anchor);
			descriptor.categories = component.categories;
			// ⛔G-04  docs/UEStaticGeometryImporter-guards.md
			descriptor.blockingCategories = CollisionEnabledHasPhysics(collision) ? component.blockingCategories : CollisionCategories{};
			descriptor.friction = component.friction;
			descriptor.restitution = component.restitution;
			descriptor.stableKey = stableKeyFor(component.actorPath, component.componentName, instanceIndex, elementIndex);
			++report.shapeCountByType[descriptor.shape.index()];
			UE_LOG(LogOGStaticImport, Verbose,
				TEXT("[StaticImport] shape key=0x%016llx type=%s %s.%s instance=%u element=%u categories=0x%08x blocking=0x%08x at=(%.3f,%.3f,%.3f) friction=%.3f restitution=%.3f"),
				static_cast<unsigned long long>(descriptor.stableKey), kShapeTypes[descriptor.shape.index()].name, *component.actorPath,
				*component.componentName, instanceIndex, elementIndex, descriptor.categories.bits, descriptor.blockingCategories.bits,
				descriptor.localToWorld[3][0], descriptor.localToWorld[3][1],
				descriptor.localToWorld[3][2], descriptor.friction, descriptor.restitution);
			shapes.push_back(std::move(descriptor));
			physicsOnly.push_back(isPhysicsOnly ? 1u : 0u);
		}

		void warnNonUniform(ComponentContext& component, const FVector& scale)
		{
			++report.nonUniformSphereOrCapsule;
			if (!component.reportedNonUniform)
			{
				component.reportedNonUniform = true;
				UE_LOG(LogOGStaticImport, Warning,
					TEXT("[StaticImport] non-uniform scale %s on a sphere or capsule of %s.%s: approximated as UE does (sphere radius x min |scale|; capsule radius x max(|X|,|Y|), length x |Z|)"),
					*scale.ToString(), *component.actorPath, *component.componentName);
			}
		}

		void importBody(ComponentContext& component, const UBodySetup& bodySetup, const FTransform& componentToWorld, uint32_t instanceIndex)
		{
			const FVector scale = componentToWorld.GetScale3D().IsNearlyZero() ? FVector(0.1) : componentToWorld.GetScale3D();
			const FTransform bodyToWorld(componentToWorld.GetRotation(), componentToWorld.GetTranslation());
			const FKAggregateGeom& geometry = bodySetup.AggGeom;

			ECollisionTraceFlag traceFlag = bodySetup.GetCollisionTraceFlag();
			if (traceFlag == CTF_UseDefault)
			{
				traceFlag = UPhysicsSettingsCore::Get()->DefaultShapeComplexity;
			}
			// ⛔G-02  docs/UEStaticGeometryImporter-guards.md
			const bool useSimpleGeometry = traceFlag != CTF_UseComplexAsSimple || bodySetup.TriMeshGeometries.Num() == 0;

			uint32_t elementIndex = 0;
			if (useSimpleGeometry)
			{
				for (const FKSphereElem& element : geometry.SphereElems)
				{
					const FKSphereElem scaled = element.GetFinalScaled(scale, FTransform::Identity);
					if (!isUniform(scale))
					{
						warnNonUniform(component, scale);
					}
					const float radius = ueFrame::lengthToSim(FMath::Max<double>(scaled.Radius, UE_KINDA_SMALL_NUMBER));
					emit(component, StaticSphere{radius}, FTransform(scaled.Center), bodyToWorld, element.GetCollisionEnabled(), instanceIndex, elementIndex++);
				}
				for (const FKBoxElem& element : geometry.BoxElems)
				{
					const FKBoxElem scaled = element.GetFinalScaled(scale, FTransform::Identity);
					const glm::vec3 halfExtents = ueFrame::halfExtentsToSim(FVector(
						FMath::Max<double>(scaled.X * 0.5, UE_KINDA_SMALL_NUMBER),
						FMath::Max<double>(scaled.Y * 0.5, UE_KINDA_SMALL_NUMBER),
						FMath::Max<double>(scaled.Z * 0.5, UE_KINDA_SMALL_NUMBER)));
					emit(component, StaticBox{halfExtents}, scaled.GetTransform(), bodyToWorld, element.GetCollisionEnabled(), instanceIndex, elementIndex++);
				}
				for (const FKSphylElem& element : geometry.SphylElems)
				{
					const FKSphylElem scaled = element.GetFinalScaled(scale, FTransform::Identity);
					if (!isUniform(scale))
					{
						warnNonUniform(component, scale);
					}
					const float radius = ueFrame::lengthToSim(FMath::Max<double>(scaled.Radius, UE_KINDA_SMALL_NUMBER));
					const float cylinderHalfLength = ueFrame::lengthToSim(FMath::Max<double>(scaled.Length * 0.5, UE_KINDA_SMALL_NUMBER));
					emit(component, StaticCapsule{radius, cylinderHalfLength + radius}, scaled.GetTransform(), bodyToWorld,
						element.GetCollisionEnabled(), instanceIndex, elementIndex++);
				}
				for (const FKTaperedCapsuleElem& element : geometry.TaperedCapsuleElems)
				{
					const FKTaperedCapsuleElem scaled = element.GetFinalScaled(scale, FTransform::Identity);
					if (!isUniform(scale))
					{
						warnNonUniform(component, scale);
					}
					const double radius0 = FMath::Max<double>(scaled.Radius0, UE_KINDA_SMALL_NUMBER);
					const double radius1 = FMath::Max<double>(scaled.Radius1, UE_KINDA_SMALL_NUMBER);
					const float meanRadius = ueFrame::lengthToSim(0.5 * (radius0 + radius1));
					const float cylinderHalfLength = ueFrame::lengthToSim(FMath::Max<double>(scaled.Length * 0.5, UE_KINDA_SMALL_NUMBER));
					emit(component, StaticCapsule{meanRadius, cylinderHalfLength + meanRadius}, scaled.GetTransform(), bodyToWorld,
						element.GetCollisionEnabled(), instanceIndex, elementIndex++);
				}

				const FVector netScale = convexNetScale(scale);
				for (const FKConvexElem& element : geometry.ConvexElems)
				{
					const uint32_t thisIndex = elementIndex++;
					const Chaos::FConvexPtr& convex = element.GetChaosConvexMesh();
					if (!convex)
					{
						++report.convexWithoutChaosMesh;
						continue;
					}
					StaticConvexHull hull;
					hull.points.reserve(static_cast<std::size_t>(convex->NumVertices()));
					for (int32 vertex = 0; vertex < convex->NumVertices(); ++vertex)
					{
						hull.points.push_back(scaledPoint(FVector(convex->GetVertex(vertex)), netScale));
					}
					emit(component, std::move(hull), FTransform::Identity, bodyToWorld, element.GetCollisionEnabled(), instanceIndex, thisIndex);
				}
				return;
			}

			elementIndex = static_cast<uint32_t>(geometry.SphereElems.Num() + geometry.BoxElems.Num() + geometry.SphylElems.Num()
				+ geometry.TaperedCapsuleElems.Num() + geometry.ConvexElems.Num());
			const bool reverseWinding = ueFrame::reversesWinding(scale.X * scale.Y * scale.Z < 0.0);
			for (const Chaos::FTriangleMeshImplicitObjectPtr& triangleMesh : bodySetup.TriMeshGeometries)
			{
				const uint32_t thisIndex = elementIndex++;
				if (!triangleMesh)
				{
					continue;
				}
				StaticTriangleMesh mesh;
				const auto& particles = triangleMesh->Particles();
				mesh.vertices.reserve(particles.Size());
				for (uint32 vertex = 0; vertex < particles.Size(); ++vertex)
				{
					mesh.vertices.push_back(scaledPoint(FVector(particles.GetX(static_cast<int32>(vertex))), scale));
				}
				const auto appendTriangles = [&mesh, reverseWinding](const auto& triangles)
				{
					mesh.indices.reserve(static_cast<std::size_t>(triangles.Num()) * 3);
					for (const auto& triangle : triangles)
					{
						mesh.indices.push_back(static_cast<uint32_t>(triangle[0]));
						mesh.indices.push_back(static_cast<uint32_t>(reverseWinding ? triangle[2] : triangle[1]));
						mesh.indices.push_back(static_cast<uint32_t>(reverseWinding ? triangle[1] : triangle[2]));
					}
				};
				const Chaos::FTrimeshIndexBuffer& elements = triangleMesh->Elements();
				if (elements.RequiresLargeIndices())
				{
					appendTriangles(elements.GetLargeIndexBuffer());
				}
				else
				{
					appendTriangles(elements.GetSmallIndexBuffer());
				}
				emit(component, std::move(mesh), FTransform::Identity, bodyToWorld, ECollisionEnabled::QueryAndPhysics, instanceIndex, thisIndex);
			}
		}

		void skip(uint32_t& counter, const TCHAR* reason, const FString& actorPath, const UPrimitiveComponent& primitive)
		{
			++counter;
			UE_LOG(LogOGStaticImport, Verbose, TEXT("[StaticImport] skip %s: %s.%s (%s)"), reason, *actorPath, *primitive.GetName(), *primitive.GetClass()->GetName());
		}

		void importComponent(const FString& actorPath, UPrimitiveComponent& primitive)
		{
			if (!primitive.IsRegistered() || primitive.GetCollisionEnabled() == ECollisionEnabled::NoCollision)
			{
				return;
			}
			if (isLandscapeCollision(primitive))
			{
				skip(report.landscapeUnsupported, TEXT("landscape"), actorPath, primitive);
				return;
			}
			if (primitive.IsSimulatingPhysics())
			{
				skip(report.simulatingSkipped, TEXT("simulating"), actorPath, primitive);
				return;
			}
			if (primitive.Mobility == EComponentMobility::Movable)
			{
				skip(report.movableSkipped, TEXT("movable"), actorPath, primitive);
				return;
			}
			if (primitive.IsA<USkinnedMeshComponent>())
			{
				skip(report.skinnedUnsupported, TEXT("skinned"), actorPath, primitive);
				return;
			}
			const UBodySetup* bodySetup = primitive.GetBodySetup();
			if (bodySetup == nullptr)
			{
				skip(report.noBodySetup, TEXT("noBodySetup"), actorPath, primitive);
				return;
			}

			ComponentContext component{actorPath};
			component.componentName = primitive.GetName();
			component.componentCollision = primitive.GetCollisionEnabled();
			component.categories = channelToCategory[primitive.GetCollisionObjectType()];
			for (const UEStaticCategoryChannel& mapping : categoryChannels)
			{
				if (primitive.GetCollisionResponseToChannel(mapping.channel) == ECR_Block)
				{
					component.blockingCategories |= CollisionCategories::single(mapping.category);
				}
			}
			if (const UPhysicalMaterial* material = primitive.BodyInstance.GetSimplePhysicalMaterial())
			{
				component.friction = material->Friction;
				component.restitution = material->Restitution;
			}

			++report.componentsImported;
			if (const UInstancedStaticMeshComponent* instanced = Cast<UInstancedStaticMeshComponent>(&primitive))
			{
				const int32 instanceCount = instanced->GetInstanceCount();
				for (int32 instance = 0; instance < instanceCount; ++instance)
				{
					FTransform instanceToWorld;
					if (instanced->GetInstanceTransform(instance, instanceToWorld, /*bWorldSpace*/ true))
					{
						++report.instancesImported;
						importBody(component, *bodySetup, instanceToWorld, static_cast<uint32_t>(instance));
					}
				}
				return;
			}
			importBody(component, *bodySetup, primitive.GetComponentTransform(), 0);
		}
	};
} // namespace

uint32_t UEStaticImportReport::shapeCount() const
{
	uint32_t total = 0;
	for (uint32_t count : shapeCountByType)
	{
		total += count;
	}
	return total;
}

UEStaticGeometryImporter::UEStaticGeometryImporter(std::initializer_list<UEStaticCategoryChannel> categoryChannels)
{
	for (const UEStaticCategoryChannel& mapping : categoryChannels)
	{
		addMapping(mapping);
	}
}

UEStaticGeometryImporter::UEStaticGeometryImporter(const std::vector<UEStaticCategoryChannel>& categoryChannels)
{
	for (const UEStaticCategoryChannel& mapping : categoryChannels)
	{
		addMapping(mapping);
	}
}

void UEStaticGeometryImporter::addMapping(const UEStaticCategoryChannel& mapping)
{
	const int32 channel = static_cast<int32>(mapping.channel);
	if (mapping.category >= kCategoryBitCount || channel < 0 || channel >= ECollisionChannel::ECC_MAX)
	{
		UE_LOG(LogOGStaticImport, Error, TEXT("[StaticImport] mapping rejected: category %u, channel %d (category must be < %u, channel < %d)"),
			mapping.category, channel, kCategoryBitCount, static_cast<int32>(ECollisionChannel::ECC_MAX));
		return;
	}
	for (const UEStaticCategoryChannel& existing : m_categoryChannels)
	{
		if (existing.category == mapping.category || existing.channel == mapping.channel)
		{
			UE_LOG(LogOGStaticImport, Error, TEXT("[StaticImport] mapping rejected: category %u, channel %d repeats a category or channel already mapped"),
				mapping.category, channel);
			return;
		}
	}
	m_categoryChannels.push_back(mapping);
	m_channelToCategory[channel] = CollisionCategories::single(mapping.category);
}

UEStaticImportResult UEStaticGeometryImporter::importWorld(UWorld& world) const
{
	const double startSeconds = FPlatformTime::Seconds();
	UEStaticImportResult result;
	WorldImport walk{m_categoryChannels, m_channelToCategory, result.report, result.description.shapes, result.physicsOnly,
		ueWorldAnchor::anchor()};

	for (TActorIterator<AActor> it(&world); it; ++it)
	{
		AActor* actor = *it;
		// ⛔G-01  docs/UEStaticGeometryImporter-guards.md
		const FString actorPath = UWorld::RemovePIEPrefix(actor->GetPathName());
		actor->ForEachComponent<UPrimitiveComponent>(false, [&walk, &actorPath](UPrimitiveComponent* primitive)
		{
			walk.importComponent(actorPath, *primitive);
		});
	}

	std::vector<StaticShapeDescriptor>& shapes = result.description.shapes;
	std::vector<std::pair<uint64_t, std::size_t>> order;
	order.reserve(shapes.size());
	for (std::size_t i = 0; i < shapes.size(); ++i)
	{
		order.emplace_back(staticDescriptorHash(shapes[i]), i);
	}
	// ⛔G-03  docs/UEStaticGeometryImporter-guards.md
	std::sort(order.begin(), order.end(), [&shapes](const auto& a, const auto& b)
	{
		const uint64_t keyA = shapes[a.second].stableKey;
		const uint64_t keyB = shapes[b.second].stableKey;
		return keyA != keyB ? keyA < keyB : a.first < b.first;
	});
	std::vector<StaticShapeDescriptor> sorted;
	std::vector<uint8_t> sortedPhysicsOnly;
	sorted.reserve(shapes.size());
	sortedPhysicsOnly.reserve(shapes.size());
	for (const auto& entry : order)
	{
		sorted.push_back(std::move(shapes[entry.second]));
		sortedPhysicsOnly.push_back(result.physicsOnly[entry.second]);
	}
	shapes = std::move(sorted);
	result.physicsOnly = std::move(sortedPhysicsOnly);

	for (std::size_t i = 1; i < shapes.size(); ++i)
	{
		if (shapes[i].stableKey == shapes[i - 1].stableKey)
		{
			++result.report.duplicateKeys;
		}
	}
	result.report.checksum = checksum(result.description);
	result.report.importSeconds = FPlatformTime::Seconds() - startSeconds;
	return result;
}

uint64_t UEStaticGeometryImporter::checksum(const StaticWorldDescription& description)
{
	return staticWorldChecksum(description);
}

void UEStaticGeometryImporter::logReport(const UEStaticImportReport& report, const TCHAR* label)
{
	FString perType;
	for (std::size_t type = 0; type < kStaticShapeTypeCount; ++type)
	{
		if (kShapeTypes[type].imported)
		{
			perType += FString::Printf(TEXT(" %s=%u"), kShapeTypes[type].name, report.shapeCountByType[type]);
		}
	}
	UE_LOG(LogOGStaticImport, Log,
		TEXT("[StaticImport] %s shapes=%u%s components=%u instances=%u checksum=0x%016llx seconds=%.4f"),
		label, report.shapeCount(), *perType, report.componentsImported, report.instancesImported,
		static_cast<unsigned long long>(report.checksum), report.importSeconds);
	UE_LOG(LogOGStaticImport, Log,
		TEXT("[StaticImport] %s skipped: movable=%u simulating=%u noBodySetup=%u elemCollisionOff=%u elemUnmappedObjectType=%u; elemPhysicsOnly=%u convexWithoutChaosMesh=%u nonUniformSphereOrCapsule=%u"),
		label, report.movableSkipped, report.simulatingSkipped, report.noBodySetup, report.elementsCollisionDisabled,
		report.elementsUnmappedObjectType, report.elementsPhysicsOnly, report.convexWithoutChaosMesh, report.nonUniformSphereOrCapsule);
	if (report.landscapeUnsupported > 0 || report.skinnedUnsupported > 0)
	{
		UE_LOG(LogOGStaticImport, Warning, TEXT("[StaticImport] %s Unsupported: landscape=%u skinned=%u components not imported"),
			label, report.landscapeUnsupported, report.skinnedUnsupported);
	}
	if (report.duplicateKeys > 0)
	{
		UE_LOG(LogOGStaticImport, Error, TEXT("[StaticImport] %s %u duplicate stableKey(s): peers may order these statics differently"),
			label, report.duplicateKeys);
	}
}

namespace
{
	bool parseChannel(const FString& text, ECollisionChannel& outChannel)
	{
		const UEnum* channelEnum = StaticEnum<ECollisionChannel>();
		int64 value = channelEnum->GetValueByNameString(text);
		if (value == INDEX_NONE)
		{
			value = channelEnum->GetValueByNameString(TEXT("ECC_") + text);
		}
		if (value == INDEX_NONE || value < 0 || value >= ECollisionChannel::ECC_MAX)
		{
			return false;
		}
		outChannel = static_cast<ECollisionChannel>(value);
		return true;
	}

	void runImportCommand(const TArray<FString>& args, UWorld* world)
	{
		if (world == nullptr)
		{
			UE_LOG(LogOGStaticImport, Error, TEXT("[StaticImport] no world"));
			return;
		}
		int32 runs = 2;
		std::vector<UEStaticCategoryChannel> categoryChannels;
		for (const FString& arg : args)
		{
			if (arg.IsNumeric())
			{
				runs = FMath::Clamp(FCString::Atoi(*arg), 1, 16);
				continue;
			}
			FString categoryText;
			FString channelText;
			ECollisionChannel channel = ECollisionChannel::ECC_WorldStatic;
			if (!arg.Split(TEXT(":"), &categoryText, &channelText) || !categoryText.IsNumeric() || !parseChannel(channelText, channel))
			{
				UE_LOG(LogOGStaticImport, Error, TEXT("[StaticImport] bad argument '%s': expected <runs> or <category>:<channel>, e.g. 4:WorldStatic"), *arg);
				return;
			}
			categoryChannels.push_back({static_cast<uint32_t>(FCString::Atoi(*categoryText)), channel});
		}
		FString mappingText;
		if (categoryChannels.empty())
		{
			for (uint32_t channel = 0; channel < kCategoryBitCount; ++channel)
			{
				categoryChannels.push_back({channel, static_cast<ECollisionChannel>(channel)});
			}
			mappingText = TEXT("identity(category=channel)");
		}
		else
		{
			for (const UEStaticCategoryChannel& mapping : categoryChannels)
			{
				mappingText += FString::Printf(TEXT("%s%u:%s"), mappingText.IsEmpty() ? TEXT("") : TEXT(","), mapping.category,
					*StaticEnum<ECollisionChannel>()->GetNameStringByValue(mapping.channel));
			}
		}

		const UEStaticGeometryImporter importer(categoryChannels);
		uint64_t firstChecksum = 0;
		uint32_t firstShapeCount = 0;
		bool identical = true;
		for (int32 run = 0; run < runs; ++run)
		{
			const UEStaticImportResult result = importer.importWorld(*world);
			UEStaticGeometryImporter::logReport(result.report, *FString::Printf(TEXT("run=%d/%d"), run + 1, runs));
			if (run == 0)
			{
				firstChecksum = result.report.checksum;
				firstShapeCount = result.report.shapeCount();
			}
			else
			{
				identical = identical && result.report.checksum == firstChecksum && result.report.shapeCount() == firstShapeCount;
			}
		}
		UE_LOG(LogOGStaticImport, Log, TEXT("[StaticImport] repeat runs=%d identical=%s checksum=0x%016llx world=%s mapping=%s"),
			runs, identical ? TEXT("yes") : TEXT("NO"), static_cast<unsigned long long>(firstChecksum),
			*UWorld::RemovePIEPrefix(world->GetPathName()), *mappingText);
		if (!identical)
		{
			UE_LOG(LogOGStaticImport, Error, TEXT("[StaticImport] repeated imports of one world differ"));
		}
	}

	FAutoConsoleCommandWithWorldAndArgs GImportStaticGeometryCommand(
		TEXT("og.sim.ImportStaticGeometry"),
		TEXT("Imports the world's static collision into a StaticWorldDescription and logs per-type counts and a checksum. ")
		TEXT("Args: [runs (default 2)] [category:channel ...] (default: identity, category N = ECollisionChannel N)."),
		FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&runImportCommand));
} // namespace
