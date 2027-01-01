/*
* FogOfWar-owned snapshot of MassBattleAgentRenderProcessor.
* See the matching header for upstream hashes and synchronization rules.
* Winyunq commercial integration: see COMMERCIAL_FEATURE_LICENSE.md.
*/

#include "MassBattleFogAgentRenderProcessor.h"
#include "FogOfWarModule.h"
#include "MassBattleFogCadence.h"
#include "MassBattleFogVisionSourceFragment.h"
#include "MassBattleUnitColorViewExtension.h"
#include "ProfilingDebugging/CsvProfiler.h"
#include "Subsystems/MassBattleFogRenderSubsystem.h"
#include "NiagaraEmitter.h"
#include "NiagaraEmitterHandle.h"
#include "NiagaraScript.h"
#include "NiagaraSystem.h"
#include "NiagaraSpriteRendererProperties.h"
#include "Materials/MaterialInterface.h"
#include "Algo/Transform.h"
#include <algorithm>
#include <atomic>
#include <cstring>

CSV_DEFINE_CATEGORY(FogMassBattleRender, true);

namespace UE::FogOfWar::Private
{
	FORCEINLINE bool IsAttackRevealState(const EAttackState State)
	{
		return State == EAttackState::PreCast_FirstExec
			|| State == EAttackState::PreCast
			|| State == EAttackState::PostCast;
	}

	constexpr uint32 MinimapTeamMask = (1u << 10) - 1u;
	constexpr uint32 MinimapAttackedBit = 1u << 10;
	constexpr uint32 MinimapSelectedBit = 1u << 11;
	constexpr uint32 MinimapFullBrightnessBit = 1u << 12;

	FORCEINLINE float EncodeMinimapUnitState(
		const int32 TeamIndex,
		const bool bAttacked,
		const bool bSelected,
		const bool bFullBrightness)
	{
		const uint32 PackedState =
			(static_cast<uint32>(FMath::Clamp(TeamIndex, 0, 1023)) & MinimapTeamMask)
			| (bAttacked ? MinimapAttackedBit : 0u)
			| (bSelected ? MinimapSelectedBit : 0u)
			| (bFullBrightness ? MinimapFullBrightnessBit : 0u);
		float PackedStateAsFloat = 0.0f;
		FMemory::Memcpy(&PackedStateAsFloat, &PackedState, sizeof(PackedStateAsFloat));
		return PackedStateAsFloat;
	}
}

// Fragments
#include "Fragments/MainType.h"
#include "Fragments/SubType.h"
#include "Fragments/StyleType.h"
#include "Fragments/Transform.h"
#include "Fragments/Collider.h"
#include "Fragments/Animation.h"
#include "Fragments/Health.h"
#include "Fragments/HealthBar.h"
#include "Rendering/MassBattleHealthDisplay.h"
#include "Fragments/TextPop.h"
#include "Fragments/Render.h"
#include "Fragments/LOD.h"
#include "Fragments/RenderBatchData.h"
#include "Fragments/GridData.h"
#include "Fragments/Obstacle.h"
#include "Fragments/Debuff.h"
#include "Fragments/Defence.h"
#include "Fragments/Appear.h"
#include "Fragments/Attack.h"
#include "Fragments/Hit.h"
#include "Fragments/Death.h"
#include "Fragments/Determinism.h"
#include "Fragments/Move.h"
#include "Fragments/Trace.h"
#include "Fragments/Event.h"
#include "Fragments/Slow.h"
#include "Fragments/Debug.h"
#include "Fragments/ProjectileHostConfig.h"
#include "Fragments/Loot.h"
#include "Components/MassBattleAgentComponent.h"

// Subsystems
#include "Subsystems/MassBattleSubsystem.h"
#include "Subsystems/MassBattleAgentSubsystem.h"
#include "Subsystems/MassBattleHashGridSubsystem.h"
#include "MassAPISubsystem.h"
#include "MassEntityManager.h"
#include "MassExecutionContext.h"
#include "MassEntityQuery.h"
#include "MassAPIStructs.h"
#include "MassCommandBuffer.h"
#include "MassProcessingTypes.h"
#include "MassBattleEnums.h"
#include "Engine/AssetManager.h"
#include "Engine/StreamableManager.h"

// Niagara / Render
#include "Rendering/MassBattleAgentRenderer.h"
#include "NiagaraComponent.h"
#include "NiagaraDataInterfaceArray.h"
#include "NiagaraDataInterfaceArrayFloat.h"
#include "NiagaraDataInterfaceArrayFunctionLibrary.h"
#include "NiagaraFunctionLibrary.h"
#include "NiagaraDataChannelPublic.h"
#include "NiagaraDataChannel.h"
#include "NiagaraDataChannelAccessor.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "UObject/Package.h"
#include "RHI.h"

// Utilities
#include "Async/ParallelFor.h"
#include "Algo/Sort.h"
#include "Containers/Queue.h"
#include "Engine/TextureRenderTarget2D.h"

namespace UE::FogOfWar::Private
{
	constexpr int32 SpriteMeshIndexSentinel = 255;
	constexpr int32 TokenFlipBit = static_cast<int32>(0x80000000);

	FORCEINLINE int32 ClampCombinationRow(const uint8 Index, const int32 NumRows)
	{
		return FMath::Clamp<int32>(static_cast<int32>(Index), 0, FMath::Max(NumRows - 1, 0));
	}

	FORCEINLINE int32 MakeMeshIndex(const FVisualizing& Rendering, const int32 NumCombinations)
	{
		if (Rendering.CurrentRepresentation == ERepresentationMode::Sprite)
		{
			return SpriteMeshIndexSentinel;
		}
		return NumCombinations > 1
			? ClampCombinationRow(Rendering.CombinationIndex, NumCombinations)
			: Rendering.CurrentLOD;
	}

	FORCEINLINE FVector4f PackAgentPrediction(const FVisualize& Visual)
	{
		const FInterpParams& Interp = Visual.InterpParams;
		const bool bEnabled = Interp.IsEnabled();
		const float MaxAge = bEnabled ? FMath::Max(Visual.MaxPositionAge, 0.f) : 0.f;
		return FVector4f(Interp.InterpSpeed, Interp.PredictTime, MaxAge, bEnabled ? 1.f : 0.f);
	}

	FMassBattleBoneInstanceState MakeBoneState(
		const FVisualizing& Rendering,
		const FPerLevelAnimState& Blend,
		const FVector4f* SnapshotDynamicParams = nullptr)
	{
		FMassBattleBoneInstanceState State;
		const bool bActive = Rendering.CurrentRepresentation != ERepresentationMode::Sprite && !Rendering.bRenderHidden;
		// 记忆单位沿用上次可见时的骨骼姿势。
		if (SnapshotDynamicParams)
		{
			uint32 Frames01 = 0;
			uint32 Frame2AndLerps = 0;
			FMemory::Memcpy(&Frames01, &SnapshotDynamicParams->X, sizeof(Frames01));
			FMemory::Memcpy(&Frame2AndLerps, &SnapshotDynamicParams->Y, sizeof(Frame2AndLerps));
			const float Frame0 = static_cast<float>(Frames01 & 0xffffu);
			const float Frame1 = static_cast<float>(Frames01 >> 16);
			const float Frame2 = static_cast<float>(Frame2AndLerps >> 16);
			const float L0 = static_cast<float>((Frame2AndLerps >> 8) & 0xffu) / 255.f;
			const float L1 = static_cast<float>(Frame2AndLerps & 0xffu) / 255.f;
			State.Track0 = FVector4f(Frame0, 0.f, Frame0, Frame0);
			State.Track1 = FVector4f(Frame1, 0.f, Frame1, Frame1);
			State.Track2 = FVector4f(-1.f, 0.f, 0.f, 0.f);
			State.Track5 = FVector4f(Frame2, 0.f, Frame2, Frame2);
			State.Track6 = FVector4f(Frame2, 0.f, Frame2, Frame2);
			State.BlendBase = FVector4f(L0, L0, 0.f, 0.f);
			State.BlendMontage = FVector4f(L1, L1, 1.f, 1.f);
			State.Flags[0] = bActive ? 256u : 0u;
			State.Flags[1] = 0xFFu; // static snapshot: no extrapolation
			return State;
		}

		const float SampleRate = static_cast<float>(Rendering.CachedSampleRate);
		State.Track0 = FVector4f(Blend.CurrentFrame0, Blend.PlayRate0 * SampleRate,
			static_cast<float>(Blend.StartFrame0), static_cast<float>(Blend.EndFrame0));
		State.Track1 = FVector4f(Blend.CurrentFrame1, Blend.PlayRate1 * SampleRate,
			static_cast<float>(Blend.StartFrame1), static_cast<float>(Blend.EndFrame1));
		State.Track2 = FVector4f(-1.f, 0.f, 0.f, 0.f);
		State.Track3 = FVector4f(Blend.CurrentFrame3, Blend.PlayRate3 * SampleRate,
			static_cast<float>(Blend.StartFrame3), static_cast<float>(Blend.EndFrame3));
		State.Track4 = FVector4f(Blend.CurrentFrame4, Blend.PlayRate4 * SampleRate,
			static_cast<float>(Blend.StartFrame4), static_cast<float>(Blend.EndFrame4));
		// Level 3 in FogOfWar stores montage in slot 2 when slots 5/6 are unused; mirror onto 5/6 for BoneCS.
		const bool bHasSlot6 = Blend.Index6 != AnimationHelpers::INVALID_ANIM_INDEX;
		if (bHasSlot6)
		{
			State.Track5 = FVector4f(Blend.CurrentFrame5, Blend.PlayRate5 * SampleRate,
				static_cast<float>(Blend.StartFrame5), static_cast<float>(Blend.EndFrame5));
			State.Track6 = FVector4f(Blend.CurrentFrame6, Blend.PlayRate6 * SampleRate,
				static_cast<float>(Blend.StartFrame6), static_cast<float>(Blend.EndFrame6));
		}
		else
		{
			const FVector4f MontageTrack(Blend.CurrentFrame2, Blend.PlayRate2 * SampleRate,
				static_cast<float>(Blend.StartFrame2), static_cast<float>(Blend.EndFrame2));
			State.Track5 = MontageTrack;
			State.Track6 = MontageTrack;
		}
		State.Track7 = FVector4f(Blend.CurrentFrame7, Blend.PlayRate7 * SampleRate,
			static_cast<float>(Blend.StartFrame7), static_cast<float>(Blend.EndFrame7));
		State.RatePrev = FVector4f(State.Track0.Y, State.Track1.Y, State.Track2.Y, State.Track3.Y);
		State.RatePrev2 = FVector4f(State.Track4.Y, State.Track5.Y, State.Track6.Y, State.Track7.Y);

		const float L0 = static_cast<float>(Blend.Lerp0) / 255.f;
		const float L1 = static_cast<float>(Blend.Lerp1) / 255.f;
		State.BlendBase = FVector4f(L0, L0, 0.f, 0.f);
		if (bHasSlot6)
		{
			const float L2 = static_cast<float>(Blend.Lerp2) / 255.f;
			const float L3 = static_cast<float>(Blend.Lerp3) / 255.f;
			const float L4 = static_cast<float>(Blend.Lerp4) / 255.f;
			const float L5 = static_cast<float>(Blend.Lerp5) / 255.f;
			State.BlendJump = FVector4f(L1, L1, L2, L2);
			State.BlendMontage = FVector4f(L3, L3, L4, L4);
			State.BlendHit = FVector4f(L5, L5, 0.f, 0.f);
		}
		else
		{
			State.BlendJump = FVector4f::Zero();
			State.BlendMontage = FVector4f(L1, L1, 1.f, 1.f);
			State.BlendHit = FVector4f::Zero();
		}

		uint32 Flags0 = (Blend.bLoop0 ? 1u : 0u)
			| (Blend.bLoop1 ? 2u : 0u)
			| (Blend.bLoop2 ? 4u : 0u)
			| (Blend.bLoop3 ? 8u : 0u)
			| (Blend.bLoop4 ? 16u : 0u)
			| ((bHasSlot6 ? Blend.bLoop5 : Blend.bLoop2) ? 32u : 0u)
			| ((bHasSlot6 ? Blend.bLoop6 : Blend.bLoop2) ? 64u : 0u)
			| (Blend.bLoop7 ? 128u : 0u)
			| (bActive ? 256u : 0u)
			| 512u;
		State.Flags[0] = Flags0;
		State.Flags[1] = Rendering.bNoFrameExtrap ? 0xFFu : 0u;
		State.Flags[2] = (static_cast<uint32>(Blend.MaskIdJumpOutgoing) & 0xFFu)
			| ((static_cast<uint32>(Blend.MaskIdJumpCurrent) & 0xFFu) << 8)
			| ((static_cast<uint32>(Blend.MaskIdMontageOutgoing) & 0xFFu) << 16)
			| ((static_cast<uint32>(Blend.MaskIdMontageCurrent) & 0xFFu) << 24);
		State.Flags[3] = static_cast<uint32>(Blend.MaskIdHit) & 0xFFu;
		return State;
	}

	FORCEINLINE FVector ResolveMeshPivotLocation(
		const FVector& EntityLocation,
		const FRotating& Rotating,
		const FScaling& Scaling,
		const FCollider& Collider)
	{
		const float Radius = Collider.Radius * Scaling.Scale;
		const float ShaftHalfHeight = Collider.Height * Scaling.Scale * 0.5f;
		const FQuat PhysicsRotation =
			FQuat(Rotating.RotationQuat) * FQuat(Collider.RelativeRotation.Quaternion());
		return EntityLocation - PhysicsRotation.RotateVector(
			FVector(0.0, 0.0, ShaftHalfHeight + Radius));
	}

	FORCEINLINE FVector4f EncodeAnimTracksA(
		const uint16 StartFrame0,
		const uint16 EndFrame0,
		const uint16 StartFrame1,
		const uint16 EndFrame1,
		const uint16 StartFrame2,
		const uint16 EndFrame2,
		const float FPS0,
		const float FPS1)
	{
		const auto PackFrames = [](const uint16 StartFrame, const uint16 EndFrame)
		{
			return (static_cast<uint32>(FMath::Min<uint16>(EndFrame, 32639u)) << 16)
				| static_cast<uint32>(StartFrame);
		};
		const auto PackFPS = [](const float FPS)
		{
			return static_cast<uint16>(
				FMath::Clamp(FMath::RoundToInt(FPS * 16.0f), 0, 65535));
		};

		const uint32 X = PackFrames(StartFrame0, EndFrame0);
		const uint32 Y = PackFrames(StartFrame1, EndFrame1);
		const uint32 Z = PackFrames(StartFrame2, EndFrame2);
		const uint16 FPS1Packed = PackFPS(FPS1);
		const uint32 W =
			(static_cast<uint32>(FMath::Min<uint16>(FPS1Packed, 32639u)) << 16)
			| static_cast<uint32>(PackFPS(FPS0));
		return FVector4f(
			*reinterpret_cast<const float*>(&X),
			*reinterpret_cast<const float*>(&Y),
			*reinterpret_cast<const float*>(&Z),
			*reinterpret_cast<const float*>(&W));
	}

	FORCEINLINE FVector4f EncodeAnimTracksB(
		const float FPS2,
		const bool bLoop0,
		const bool bLoop1,
		const bool bLoop2,
		const bool bNoFrameExtrap)
	{
		const uint16 FPS2Packed = static_cast<uint16>(
			FMath::Clamp(FMath::RoundToInt(FPS2 * 16.0f), 0, 65535));
		const uint32 X =
			static_cast<uint32>(FPS2Packed)
			| (bLoop0 ? 1u << 16 : 0u)
			| (bLoop1 ? 1u << 17 : 0u)
			| (bLoop2 ? 1u << 18 : 0u)
			| (bNoFrameExtrap ? 1u << 19 : 0u);
		return FVector4f(*reinterpret_cast<const float*>(&X), 0.0f, 0.0f, 0.0f);
	}

	FORCEINLINE void WriteParentRelativeTransform(
		FAgentRenderBatchData& Data,
		const int32 InstanceId,
		const FVector& ParentLocation,
		const FQuat& FacingRotation,
		const FVector& RenderLocation,
		const FQuat& RenderRotation,
		const FVector& RenderScale)
	{
		Data.LocationArray[InstanceId] = ParentLocation;
		Data.OrientationArray[InstanceId] = FQuat4f(FacingRotation);
		Data.ScaleArray[InstanceId] = FVector3f::OneVector;

		const FQuat InverseFacing = FacingRotation.Inverse();
		Data.RelLocArray[InstanceId] = FVector3f(
			InverseFacing.RotateVector(RenderLocation - ParentLocation));
		Data.RelRotArray[InstanceId] = FQuat4f(InverseFacing * RenderRotation);
		Data.RelScaleArray[InstanceId] = FVector3f(RenderScale);
	}
}

// --------------------------------------------------------------------------------
// Custom Writer for Bulk Access
// --------------------------------------------------------------------------------
struct FFogMassTextPopWriter : public FNDCWriterBase
{
	FNiagaraDataChannelVariableBuffer* PositionBuffer = nullptr;
	FNiagaraDataChannelVariableBuffer* LocationBuffer = nullptr;
	FNiagaraDataChannelVariableBuffer* ParamsBuffer = nullptr; // Vector4
	FNiagaraDataChannelVariableBuffer* SubTypeBuffer = nullptr;

	bool bLocationIsLWC = false;
	bool bParamsIsLWC = false;

	void InitBuffers()
	{
		const auto& Layout = Data->GetLayoutInfo();
		for (const auto& Pair : Layout->GetGameDataLayout().VariableIndices)
		{
			const FName Name = Pair.Key.GetName();
			// Niagara 位置字段直接接收世界坐标。
			if (Name == TEXT("TextPosition")) PositionBuffer = Data->FindVariableBuffer(Pair.Key);
			// 旧通道的坐标字段随资源选择单精度或大世界精度。
			else if (Name == TEXT("TextLocation"))
			{
				LocationBuffer = Data->FindVariableBuffer(Pair.Key);
				bLocationIsLWC = Pair.Key.GetSizeInBytes() == sizeof(FVector);
			}
			// 样式字段按通道布局编码字号和偏移。
			else if (Name == TEXT("TextValueStyleScaleOffset"))
			{
				ParamsBuffer = Data->FindVariableBuffer(Pair.Key);
				bParamsIsLWC = Pair.Key.GetSizeInBytes() == sizeof(FVector4);
			}
			// 只有声明了单位子类型字段的资源才按兵种分组。
			else if (Name == TEXT("SubType")) SubTypeBuffer = Data->FindVariableBuffer(Pair.Key);
		}
	}

	void AppendBatch(int32 WriteOffset, TConstArrayView<FVector> Locs, TConstArrayView<FVector4f> Params, int32 SubTypeVal)
	{
		const int32 BatchCount = Locs.Num();

		auto BulkCopy = [&](FNiagaraDataChannelVariableBuffer* Buf, const void* Src, int32 ElementSize)
		{
			// 通道的变量宽度决定当前批次能否按此格式写入。
			if (Buf->Data.Num() >= (WriteOffset + BatchCount) * ElementSize)
			{
				uint8* Dest = Buf->Data.GetData() + (WriteOffset * ElementSize);
				FMemory::Memcpy(Dest, Src, BatchCount * ElementSize);
			}
		};

		// 位置通道直接使用世界坐标。
		if (PositionBuffer)
		{
			BulkCopy(PositionBuffer, Locs.GetData(), sizeof(FVector));
		}

		// 旧版飘字资源将位置存放在 TextLocation。
		if (LocationBuffer)
		{
			// 大世界坐标通道保留双精度，普通通道转换为单精度。
			if (bLocationIsLWC)
			{
				BulkCopy(LocationBuffer, Locs.GetData(), sizeof(FVector));
			}
			else
			{
				TArray<FVector3f> Locs3f;
				Locs3f.Reserve(BatchCount);
				for (const FVector& L : Locs)
				{
					Locs3f.Add((FVector3f)L);
				}
				BulkCopy(LocationBuffer, Locs3f.GetData(), sizeof(FVector3f));
			}
		}

		// 只向使用文字参数的资源发送样式和缩放。
		if (ParamsBuffer)
		{
			// 双精度参数通道需要将四个样式分量一并扩展。
			if (bParamsIsLWC)
			{
				TArray<FVector4> ParamsDouble;
				ParamsDouble.Reserve(BatchCount);
				for (const FVector4f& P : Params)
				{
					ParamsDouble.Add(FVector4(P));
				}
				BulkCopy(ParamsBuffer, ParamsDouble.GetData(), sizeof(FVector4));
			}
			else
			{
				BulkCopy(ParamsBuffer, Params.GetData(), sizeof(FVector4f));
			}
		}

		// 需要按单位类型着色的飘字通道才接收子类型列。
		if (SubTypeBuffer && SubTypeBuffer->Data.Num() >= (WriteOffset + BatchCount) * sizeof(int32))
		{
			int32* Dest = reinterpret_cast<int32*>(SubTypeBuffer->Data.GetData() + (WriteOffset * sizeof(int32)));
			for (int32 i = 0; i < BatchCount; ++i)
			{
				Dest[i] = SubTypeVal;
			}
		}
	}
};

UMassBattleFogAgentRenderProcessor::UMassBattleFogAgentRenderProcessor()
	: EntityQuery(*this)
	, MapSnapshotQuery(*this)
	, VisibilityWorkSetQuery(*this)
{
	ActiveRenderEntityCollection = MakeShared<UE::Mass::FEntityCollection>();
}

void UMassBattleFogAgentRenderProcessor::ConfigureQueries(const TSharedRef<FMassEntityManager>& EntityManager)
{
	// Configure the real MassBattleFrame processor as well. When no active fog
	// scene actor exists Execute delegates directly to this base implementation.
	Super::ConfigureQueries(EntityManager);
	NonAgentQuery.Initialize(EntityManager);
	ConfigureNonAgentQuery(NonAgentQuery);

	FEntityQueryBuilder(EntityQuery)
		.All<FAgentTag>()
		.Optional<FAppearingTag, FDyingTag>()
		.All<FSubType, FStyleType, FTeam, FLocating, FRotating, FCollider, FVisualize, FHealth, FHealthBar, FAppear, FAttack, FHit, FDeath, FDefence, FDebuffing>(MARO)
		.All<FEntityFlagFragment, FDeterminism, FScaling, FVisualizing, FTextPop, FAttacking>(MARW)
		.Optional<FMove>(MARO)
		.Optional<FMoving>(MARW)
		.Optional<FMassBattleFogLastSeenFragment>(MARW)
		.All<FAnimating>(MARW)
		.All<FLODShared, FAnimShared, FTracingShared>(MARO)
		.Optional<FMassBattleFogVisionSourceFragment>(MARO)
		.Optional<FAgentEvent>(MARO)
		.RegisterWithProcessor(*this);

	FEntityQueryBuilder(MapSnapshotQuery)
		.All<FAgentTag>()
		.All<FEntityFlagFragment, FTeam, FLocating>(MARO)
		.Optional<FMoving, FVisualize, FSubType, FAttacking>(MARO)
		.Optional<FMassBattleFogLastSeenFragment>(MARO)
		.Optional<FMassBattleFogVisionSourceFragment>(MARO)
		.RegisterWithProcessor(*this);

	FEntityQueryBuilder(VisibilityWorkSetQuery)
		.All<FAgentTag>()
		.All<FEntityFlagFragment, FTeam, FLocating, FVisualize, FSubType, FAttacking>(MARO)
		.Optional<FMassBattleFogLastSeenFragment>(MARO)
		.Optional<FMassBattleFogVisionSourceFragment>(MARO)
		.RegisterWithProcessor(*this);

}

int32 UMassBattleFogAgentRenderProcessor::FindOrCreateProxy(
	const FMassEntityHandle Entity,
	const int32 RendererId,
	const int32 SubTypeIndex,
	const FSoftObjectPath& RendererClass)
{
	// 实体索引首次出现在可见集合时扩展反向表，空位没有代理。
	if (ProxyIdByEntityIndex.Num() <= Entity.Index)
	{
		const int32 OldNum = ProxyIdByEntityIndex.Num();
		ProxyIdByEntityIndex.SetNum(Entity.Index + 1, EAllowShrinking::No);
		for (int32 Index = OldNum; Index < ProxyIdByEntityIndex.Num(); ++Index)
		{
			ProxyIdByEntityIndex[Index] = INDEX_NONE;
		}
	}

	int32& ProxyIdByIndex = ProxyIdByEntityIndex[Entity.Index];
	// 已分配过渲染代理的索引需要区分同一实体和索引复用。
	if (ProxyIdByIndex != INDEX_NONE)
	{
		FMassBattleFogRenderProxy& Existing = ProxyPool[ProxyIdByIndex];
		// 同一代实体重返视野时保留原来的渲染身份。
		if (Existing.Entity == Entity)
		{
			// 兵种编号相同时，切换模型也需要重新分配实例槽。
			if (Existing.RendererId != RendererId)
			{
				DeactivateProxy(ProxyIdByIndex);
				Existing.RendererId = RendererId;
				Existing.SubTypeIndex = SubTypeIndex;
				Existing.RendererClass = RendererClass;
				Existing.DenseBatchId = INDEX_NONE;
				Existing.DenseInstanceId = INDEX_NONE;
				Existing.RandomSlotCache.Reset();
				Existing.RandomSlotSubIndexKey = INDEX_NONE;
				Existing.bSnapOnNextUpdate = true;
			}
			return ProxyIdByIndex;
		}

		// Entity indices are recycled by Mass. Never let a stale serial number
		// inherit the old entity's work-set membership or interpolation identity.
		ReleaseProxy(ProxyIdByIndex);
	}

	const int32 NewProxyId = FreeProxyIds.IsEmpty()
		? ProxyPool.AddDefaulted()
		: FreeProxyIds.Pop(EAllowShrinking::No);
	FMassBattleFogRenderProxy& Proxy = ProxyPool[NewProxyId];
	Proxy.Entity = Entity;
	Proxy.RendererId = RendererId;
	Proxy.SubTypeIndex = SubTypeIndex;
	Proxy.RendererClass = RendererClass;
	ProxyIdByIndex = NewProxyId;
	return NewProxyId;
}

void UMassBattleFogAgentRenderProcessor::ActivateProxy(const int32 ProxyId)
{
	FMassBattleFogRenderProxy& Proxy = ProxyPool[ProxyId];
	auto& WorkSet = RenderWorkSets.FindOrAdd(Proxy.RendererId);
	if (WorkSet.RendererClass.IsNull())
	{
		WorkSet.RendererClass = Proxy.RendererClass;
		WorkSet.DisplaySubTypeIndex = Proxy.SubTypeIndex;
	}
	Proxy.ActiveListIndex = WorkSet.ActiveProxyIds.Add(ProxyId);
	Proxy.bSnapOnNextUpdate = true;
	Proxy.PendingRemovalStartSimTime = -1.0;
	++WorkSet.MembershipVersion;
	++ActiveWorkSetMembershipVersion;
}

void UMassBattleFogAgentRenderProcessor::DeactivateProxy(const int32 ProxyId)
{
	FMassBattleFogRenderProxy& Proxy = ProxyPool[ProxyId];
	// 已离开视野的实体还保留缓动数据，回收其索引时不再移除第二次。
	if (Proxy.ActiveListIndex == INDEX_NONE) return;

	auto& WorkSet = RenderWorkSets.FindChecked(Proxy.RendererId);
	auto& Active = WorkSet.ActiveProxyIds;
	// 尾元素补位后同步修正反向索引。移除的正是尾元素时，最后一步清空它的索引。
	const int32 Slot = Proxy.ActiveListIndex;
	const int32 Moved = Active.Last();
	Active[Slot] = Moved;
	ProxyPool[Moved].ActiveListIndex = Slot;
	Active.Pop(EAllowShrinking::No);
	Proxy.ActiveListIndex = INDEX_NONE;
	Proxy.bSnapOnNextUpdate = true;
	++WorkSet.MembershipVersion;
	++ActiveWorkSetMembershipVersion;
}

void UMassBattleFogAgentRenderProcessor::ReleaseProxy(const int32 ProxyId)
{
	DeactivateProxy(ProxyId);
	auto& Proxy = ProxyPool[ProxyId];
	ProxyIdByEntityIndex[Proxy.Entity.Index] = INDEX_NONE;
	Proxy = FMassBattleFogRenderProxy{};
	FreeProxyIds.Add(ProxyId);
}

void UMassBattleFogAgentRenderProcessor::QueueRendererClassLoad(
	const TSoftClassPtr<AMassBattleAgentRenderer>& RendererClass)
{
	// 未指定模型或资源已驻留时不发起加载。
	if (RendererClass.IsNull() || RendererClass.IsValid())
	{
		return;
	}

	const FSoftObjectPath ClassPath = RendererClass.ToSoftObjectPath();
	// 同一种渲染类由所有相关单位共享一次异步加载。
	if (RendererClassLoadHandles.Contains(ClassPath))
	{
		return;
	}

	RendererClassLoadHandles.Add(
		ClassPath,
		UAssetManager::GetStreamableManager().RequestAsyncLoad(
			ClassPath,
			FStreamableDelegate(),
			FStreamableManager::DefaultAsyncLoadPriority,
			false,
			false,
			TEXT("FogVisibleAgentRenderer")));
}

void UMassBattleFogAgentRenderProcessor::RefreshActiveRenderWorkSet(
	FMassExecutionContext& ProcessingContext,
	UMassAPISubsystem& MassAPI,
	UMassBattleSubsystem& MassBattle,
	UMassBattleAgentSubsystem& AgentSubsystem,
	UMassBattleFogRenderSubsystem& FogRenderSubsystem,
	const bool bAllowRemoval,
	const double SimulationTime)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FogOfWar_RefreshActiveRenderWorkSet);
	++VisibilityEpoch;
	std::atomic<int32> SpatialCandidateVisits{0};
	std::atomic<int32> FogVisibilityTests{0};
	const bool bPrimeRendererClasses = !bRenderWorkSetInitialized;

	struct FFogVisibleAdmission
	{
		FMassEntityHandle Entity;
		int32 SubTypeIndex = INDEX_NONE;
		FSoftObjectPath RendererClass;
		int32 ExistingProxyId = INDEX_NONE;
		uint8 VisibilityState = 0;
		bool bFriendly = false;
	};
	FParallelGatherer<FFogVisibleAdmission> VisibleAdmissionGatherer;
	FParallelGatherer<TSoftClassPtr<AMassBattleAgentRenderer>> PrimeRendererClassGatherer;

	{
		// Parallel world-scale visibility & vision-source pass across contiguous Mass chunks.
		// Only visible/admitted candidates are gathered and applied serially on the GameThread.
		TRACE_CPUPROFILER_EVENT_SCOPE(FogOfWar_RefreshActiveRenderWorkSet_ChunkQuery);
		MBForEachEntityChunk<MBParallelToggle::RenderProcessor>(
			VisibilityWorkSetQuery,
			ProcessingContext,
			[&, this](FMassExecutionContext& VisibilityContext)
			{
				const int32 NumEntities = VisibilityContext.GetNumEntities();
				const auto FlagsList = VisibilityContext.GetFragmentView<FEntityFlagFragment>();
				const auto TeamList = VisibilityContext.GetFragmentView<FTeam>();
				const auto LocatingList = VisibilityContext.GetFragmentView<FLocating>();
				const auto RenderList = VisibilityContext.GetFragmentView<FVisualize>();
				const auto SubTypeList = VisibilityContext.GetFragmentView<FSubType>();
				const auto AttackingList = VisibilityContext.GetFragmentView<FAttacking>();
				const auto LastSeenList =
					VisibilityContext.GetFragmentView<FMassBattleFogLastSeenFragment>();
				const bool bHasLastSeen = LastSeenList.Num() == NumEntities;
				const FMassBattleFogVisionSourceFragment* FogPolicy =
					VisibilityContext.GetConstSharedFragmentPtr<FMassBattleFogVisionSourceFragment>();
				const EMassBattleFogVisibilityPolicy VisibilityPolicy = FogPolicy
					? FogPolicy->VisibilityPolicy
					: EMassBattleFogVisibilityPolicy::Standard;

				int32 LocalFogTests = 0;
				auto& LocalVisible = VisibleAdmissionGatherer.GetThreadBuffer();

				for (int32 Index = 0; Index < NumEntities; ++Index)
				{
					const FEntityFlagFragment& Flags = FlagsList[Index];
					// 未激活、关闭显示或没有渲染类的单位不占用渲染代理。
					if (!Flags.HasFlag(ActivatedFlag) || !RenderList[Index].bEnable || RenderList[Index].RendererClass.IsNull())
					{
						continue;
					}
					// 第一次进入战场时预载已启用的渲染类。
					if (bPrimeRendererClasses && !RenderList[Index].RendererClass.IsNull())
					{
						PrimeRendererClassGatherer.GetThreadBuffer().Add(RenderList[Index].RendererClass);
					}

					const FMassEntityHandle Entity = VisibilityContext.GetEntity(Index);
					const FVector& Location = LocatingList[Index].Location;
					const int32 TeamIndex = TeamList[Index].index;

					// 视野边界外的单位只在后面的记忆建筑处理中保留。
					if (!FogRenderSubsystem.IsInsideRenderWindow(Location)) continue;

					int32 ExistingActiveProxyId = INDEX_NONE;
					const FMassBattleFogRenderProxy* ExistingActiveProxy = nullptr;
					// 新实体索引尚未进入过视野时没有可复用的代理。
					if (ProxyIdByEntityIndex.IsValidIndex(Entity.Index))
					{
						const int32 CandidateProxyId = ProxyIdByEntityIndex[Entity.Index];
						// 只有同一代实体仍在活跃列表中的代理可以沿用。
						if (CandidateProxyId != INDEX_NONE
							&& ProxyPool[CandidateProxyId].Entity == Entity
							&& ProxyPool[CandidateProxyId].ActiveListIndex != INDEX_NONE)
						{
							ExistingActiveProxyId = CandidateProxyId;
							ExistingActiveProxy = &ProxyPool[CandidateProxyId];
						}
					}
					const FSoftObjectPath RendererClassPath = RenderList[Index].RendererClass.ToSoftObjectPath();
					const bool bReuseProxy = ExistingActiveProxy && ExistingActiveProxy->RendererClass == RendererClassPath;
					if (!bAllowRemoval && bReuseProxy
						&& ExistingActiveProxy->PendingRemovalStartSimTime < 0.0)
					{
						continue;
					}

					const bool bFriendly = FogRenderSubsystem.IsFriendlyTeam(TeamIndex);
					const bool bAttackRevealed = !bFriendly
						&& ((Flags.HasFlag(AttackingFlag)
							&& UE::FogOfWar::Private::IsAttackRevealState(AttackingList[Index].State))
							|| FogRenderSubsystem.IsAttackRevealActive(Entity));
					++LocalFogTests;
					const uint8 State = FogRenderSubsystem.GetVisibilityInWindow(bFriendly, Location, bAttackRevealed);
					const bool bDrawMarker = VisibilityPolicy == EMassBattleFogVisibilityPolicy::AlwaysFogVisible
						|| (VisibilityPolicy == EMassBattleFogVisibilityPolicy::RememberLastSeen && bHasLastSeen
							&& LastSeenList[Index].bHasSnapshot
							&& FogRenderSubsystem.IsInsideRenderWindow(LastSeenList[Index].SnapshotLocation));
					// 深雾和保留区不接纳新单位，常亮标记和记忆建筑例外。
					if (State < 2u && !bDrawMarker) continue;

					FFogVisibleAdmission Admission;
					Admission.Entity = Entity;
					Admission.SubTypeIndex = SubTypeList[Index].Index;
					Admission.RendererClass = RendererClassPath;
					Admission.ExistingProxyId = bReuseProxy ? ExistingActiveProxyId : INDEX_NONE;
					Admission.VisibilityState = FMath::Max<uint8>(State, 2u);
					Admission.bFriendly = bFriendly;
					LocalVisible.Add(MoveTemp(Admission));
				}

				SpatialCandidateVisits.fetch_add(NumEntities, std::memory_order_relaxed);
				FogVisibilityTests.fetch_add(LocalFogTests, std::memory_order_relaxed);
			});
	}

	// 首轮预载由游戏线程统一提交资源请求。
	if (bPrimeRendererClasses)
	{
		PrimeRendererClassGatherer.Merge();
		for (const auto& RendererClass : PrimeRendererClassGatherer.Items)
		{
			QueueRendererClassLoad(RendererClass);
		}
	}

	VisibleAdmissionGatherer.Merge();
	for (const FFogVisibleAdmission& Admission : VisibleAdmissionGatherer.Items)
	{
		const int32 RendererId = MassBattle.GetOrCreateAgentRendererId(Admission.RendererClass);
		if (RendererId == INDEX_NONE)
		{
			continue;
		}
		const int32 ProxyId = Admission.ExistingProxyId != INDEX_NONE
			? Admission.ExistingProxyId
			: FindOrCreateProxy(Admission.Entity, RendererId, Admission.SubTypeIndex, Admission.RendererClass);

		FMassBattleFogRenderProxy& Proxy = ProxyPool[ProxyId];
		Proxy.FogVisibilityState = Admission.VisibilityState;
		Proxy.bFriendlyTeam = Admission.bFriendly;
		Proxy.PendingRemovalStartSimTime = -1.0;
		Proxy.LastVisibleEpoch = VisibilityEpoch;
		// 新进入视野的代理才占用一个活跃槽位。
		if (Proxy.ActiveListIndex == INDEX_NONE)
		{
			QueueRendererClassLoad(TSoftClassPtr<AMassBattleAgentRenderer>(Admission.RendererClass));
			ActivateProxy(ProxyId);
		}
	}

	TRACE_CPUPROFILER_EVENT_SCOPE(FogOfWar_RefreshActiveRenderWorkSet_Tail);

	// Admission runs at the fresh mask rate, while removals converge at 3 Hz.
	// Only a convergence pass scans the previous Active set.
	if (bAllowRemoval)
	{
		for (auto& WorkSetPair : RenderWorkSets)
		{
			TArray<int32>& Active = WorkSetPair.Value.ActiveProxyIds;
			for (int32 ActiveIndex = Active.Num() - 1; ActiveIndex >= 0; --ActiveIndex)
			{
				const int32 ProxyId = Active[ActiveIndex];

				FMassBattleFogRenderProxy& Proxy = ProxyPool[ProxyId];
				// 已离场的实体直接归还代理，跳过视野缓退。
				if (!MassAPI.IsValid(Proxy.Entity))
				{
					ReleaseProxy(ProxyId);
					continue;
				}
				// 本轮仍可见的单位取消待移除状态。
				if (Proxy.LastVisibleEpoch == VisibilityEpoch)
				{
					Proxy.PendingRemovalStartSimTime = -1.0;
					continue;
				}

			// Remembered structures may stay at a snapshot that is inside the
			// camera window even after their live entity has moved elsewhere.
				const FMassBattleFogVisionSourceFragment* FogPolicy =
					MassAPI.GetConstSharedFragmentPtr<FMassBattleFogVisionSourceFragment>(Proxy.Entity);
				const bool bRememberLastSeen = FogPolicy
					&& FogPolicy->VisibilityPolicy == EMassBattleFogVisibilityPolicy::RememberLastSeen;
				const FMassBattleFogLastSeenFragment* LastSeen = bRememberLastSeen
					? MassAPI.GetFragmentPtr<FMassBattleFogLastSeenFragment>(Proxy.Entity)
					: nullptr;
				const bool bKeepSnapshot = bRememberLastSeen
					&& LastSeen && LastSeen->bHasSnapshot
					&& FogRenderSubsystem.IsInsideRenderWindow(LastSeen->SnapshotLocation);
				// 已探索的建筑保留最后可见位置，不跟随隐藏的真实位置。
				if (bKeepSnapshot)
				{
					Proxy.LastVisibleEpoch = VisibilityEpoch;
					Proxy.PendingRemovalStartSimTime = -1.0;
					continue;
				}

				const double RemovalDelay = FogRenderSubsystem.GetUnitVisibilityRemovalDelay();
				// 首次离开视野或逻辑帧回退时重新记录离场起点。
				if (Proxy.PendingRemovalStartSimTime < 0.0 || Proxy.PendingRemovalStartSimTime > SimulationTime)
				{
					Proxy.PendingRemovalStartSimTime = SimulationTime;
				}
				// 在配置的缓退期内保留渲染身份。
				if (SimulationTime - Proxy.PendingRemovalStartSimTime < RemovalDelay)
				{
					continue;
				}

			// Actor-backed representations must leave their ticking pooled actor
			// when the proxy leaves the Active work set. This is a delta-sized queue
			// operation and does not change Mass tags or scan hidden entities.
				FVisualizing* Rendering = MassAPI.GetFragmentPtr<FVisualizing>(Proxy.Entity);
				// 退出视野时只归还可换绑的模型，固定绑定对象不入池。
				if (Rendering
					&& Rendering->bIsBindingActorSwappable
					&& (IsValid(Rendering->BindingActorPtr) || IsValid(Rendering->BindingComponentPtr)))
				{
					// 回收队列使用单位稳定编号定位模型宿主。
					if (const FDeterminism* Determinism = MassAPI.GetFragmentPtr<FDeterminism>(Proxy.Entity))
					{
						AgentSubsystem.ActorRecycleQueue.Enqueue({ Proxy.Entity, Determinism->UniqueID });
					}
				}

				DeactivateProxy(ProxyId);
			}
		}
	}

	bRenderWorkSetInitialized = true;
	LastRenderWorkSetRevision = FogRenderSubsystem.GetRenderWorkSetRevision();

	CSV_CUSTOM_STAT(FogMassBattleRender, SpatialCandidates, SpatialCandidateVisits.load(), ECsvCustomStatOp::Set);
	CSV_CUSTOM_STAT(FogMassBattleRender, FogVisibilityTests, FogVisibilityTests.load(), ECsvCustomStatOp::Set);
	CSV_CUSTOM_STAT(FogMassBattleRender, FogVisibleCandidates, VisibleAdmissionGatherer.Items.Num(), ECsvCustomStatOp::Set);
}

void UMassBattleFogAgentRenderProcessor::SetBatchFrameCount(
	FAgentRenderBatchData& Data,
	const int32 Count)
{
	// A skipped/disabled entity must remain hidden. Reset only the two byte masks;
	// payload and per-slot scratch retain their storage and grow only at the tail.
	Data.FreeSlotArray.SetNumUninitialized(Count, EAllowShrinking::No);
	Data.IsHiddenArray.SetNumUninitialized(Count, EAllowShrinking::No);
	// 非空批次先标记为隐藏，只有本帧被提交的实例才显现。
	if (Count)
	{
		FMemory::Memset(Data.FreeSlotArray.GetData(), 1, Count * sizeof(bool));
		FMemory::Memset(Data.IsHiddenArray.GetData(), 1, Count * sizeof(bool));
	}
	Data.CoolDowns.SetNum(Count, EAllowShrinking::No);
	Data.LocationArray.SetNumUninitialized(Count, EAllowShrinking::No);
	Data.OrientationArray.SetNumUninitialized(Count, EAllowShrinking::No);
	Data.ScaleArray.SetNumUninitialized(Count, EAllowShrinking::No);
	Data.DynamicParams0_Array.SetNumUninitialized(Count, EAllowShrinking::No);
	Data.HealthBar_Opacity_CurrentRatio_TargetRatio_Array.SetNumUninitialized(Count, EAllowShrinking::No);
	if (Data.bUseHealthBarDetailsArray)
	{
		Data.HealthBarDetailsArray.SetNum(Count, EAllowShrinking::No);
	}
	if (Data.bUseCustomDataArray)
	{
		Data.CustomDataArray.SetNumZeroed(Count, EAllowShrinking::No);
	}
	Data.CurrentLODArray.SetNumUninitialized(Count, EAllowShrinking::No);
	Data.StyleArray.SetNumUninitialized(Count, EAllowShrinking::No);
	Data.VelocityArray.SetNumUninitialized(Count, EAllowShrinking::No);
	Data.AngVelArray.SetNumUninitialized(Count, EAllowShrinking::No);
	Data.InterpParamsArray.SetNumUninitialized(Count, EAllowShrinking::No);
	Data.AnimTracksA.SetNumUninitialized(Count, EAllowShrinking::No);
	Data.AnimTracksB.SetNumUninitialized(Count, EAllowShrinking::No);
	Data.UniqueIDArray.SetNumZeroed(Count, EAllowShrinking::No);
	Data.RelLocArray.SetNumUninitialized(Count, EAllowShrinking::No);
	Data.RelRotArray.SetNumUninitialized(Count, EAllowShrinking::No);
	Data.RelScaleArray.SetNumUninitialized(Count, EAllowShrinking::No);
	Data.BoneStateArray.BeginPack();
	Data.BoneStateArray.Write().SetNum(Count, EAllowShrinking::No);
	Data.TokenFlipUntilFrameArray.SetNumZeroed(Count, EAllowShrinking::No);
	Data.RagdollIndexBySlot.Init(INDEX_NONE, Count);
	Data.RagdollIntentBySlot.SetNumZeroed(Count, EAllowShrinking::No);
	Data.RagdollInputs.SetNum(Count, EAllowShrinking::No);
	Data.RagdollConsumedBySlot.SetNumZeroed(Count, EAllowShrinking::No);
	Data.LiveMeshBySlot.SetNumZeroed(Count, EAllowShrinking::No);
	Data.LiveCapsuleBySlot.SetNum(Count, EAllowShrinking::No);
	Data.RagdollCollisionBySlot.SetNumZeroed(Count, EAllowShrinking::No);
	Data.RandomSlotCache.SetNumZeroed(Count * Data.Combination.NumGroupSlots, EAllowShrinking::No);
	Data.RandomSlotSubIndexKey.Init(INDEX_NONE, Count);
	for (TArray<int32>& SlotArray : Data.GroupSlotIdxArrays)
	{
		SlotArray.SetNumZeroed(Count, EAllowShrinking::No);
	}
}

void UMassBattleFogAgentRenderProcessor::WriteFogGroupSlotIndices(
	FAgentRenderBatchData& Data, const FVisualizing& Rendering, const int32 InstanceId,
	FMassBattleFogRenderProxy& Proxy, const FStyleType& StyleType, const int32 AgentUniqueID)
{
	const FMassBattleAgentCombinationRecipe& Recipe = Data.Combination;
	// 未启用分组网格的批次不需要生成部件组合。
	if (Recipe.NumGroupSlots <= 0 || !Data.bUseGroupSlotArrays || Recipe.SlotCombinationMap.IsEmpty())
	{
		return;
	}
	const int32 R = Recipe.NumGroupSlots;
	const int32 RowIdx = FMath::Clamp(
		UE::FogOfWar::Private::ClampCombinationRow(Rendering.CombinationIndex, Recipe.SlotCombinationMap.Num() / R),
		0,
		FMath::Max(Recipe.NumCombinations - 1, 0));
	const int32 Row = RowIdx * R;
	const bool bHasRandomCells = Recipe.SlotRandomOffsets.Num() == Recipe.SlotCombinationMap.Num() + 1;

	if (Proxy.RandomSlotCache.Num() != R || Proxy.RandomSlotSubIndexKey != StyleType.SubIndex)
	{
		Proxy.RandomSlotCache.Init(0, R);
		Proxy.RandomSlotSubIndexKey = StyleType.SubIndex;
	}

	TArray<int32, TInlineAllocator<8>> VariantVersionPerLane;
	bool bVariantDecodeAttempted = false;
	bool bVariantDecodeOk = false;

	for (int32 s = 0; s < R && s < Data.GroupSlotIdxArrays.Num(); ++s)
	{
		if (!Data.GroupSlotIdxArrays[s].IsValidIndex(InstanceId))
		{
			Data.GroupSlotIdxArrays[s].SetNumZeroed(InstanceId + 1);
		}
		const int32 TableIdx = Row + s;
		int32 Value = Recipe.SlotCombinationMap.IsValidIndex(TableIdx) ? Recipe.SlotCombinationMap[TableIdx] : 0;
		if (bHasRandomCells)
		{
			const int32 Begin = Recipe.SlotRandomOffsets[TableIdx];
			const int32 End = Recipe.SlotRandomOffsets[TableIdx + 1];
			const int32 Count = End - Begin;
			if (Count > 0 && Recipe.SlotRandomValues.IsValidIndex(End - 1))
			{
				int32& Cached = Proxy.RandomSlotCache[s];
				if (Cached == 0)
				{
					if (!bVariantDecodeAttempted)
					{
						bVariantDecodeAttempted = true;
						VariantVersionPerLane.SetNumUninitialized(R);
						bVariantDecodeOk = DecodeStyleVariant(Recipe, RowIdx, StyleType.SubIndex, VariantVersionPerLane.GetData(), R);
						if (!bVariantDecodeOk)
						{
							bVariantDecodeOk = DecodeStyleVariant(Recipe, RowIdx, 0, VariantVersionPerLane.GetData(), R);
						}
					}
					if (bVariantDecodeOk && VariantVersionPerLane.IsValidIndex(s))
					{
						const int32 LaneVersion = VariantVersionPerLane[s];
						Cached = LaneVersion == INDEX_NONE ? 0 : 1 + LaneVersion;
					}
					else
					{
						Cached = 1 + Recipe.SlotRandomValues[Begin + FRandomStream(
							static_cast<int32>(HashCombine(static_cast<uint32>(AgentUniqueID), static_cast<uint32>(s))))
							.RandHelper(Count)];
					}
				}
				if (Cached > 0)
				{
					Value = Cached;
				}
			}
		}

		if (Rendering.bRenderHidden)
		{
			Value = 0;
		}
		else if (Value > 0 && Recipe.SlotEntryCounts.IsValidIndex(s) && Recipe.SlotEntryCounts[s] > 0)
		{
			Value += static_cast<int32>(Rendering.CurrentRenderBlockId) * Recipe.SlotEntryCounts[s];
		}

		Data.GroupSlotIdxArrays[s][InstanceId] = Value;
	}
}

void UMassBattleFogAgentRenderProcessor::PrepareDenseRenderFrame(
	UMassAPISubsystem& MassAPI,
	UMassBattleSubsystem& MassBattle,
	TArray<FMassEntityHandle>* OutActiveRenderEntities)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FogAgentPrepareDenseRenderFrame);
	// A renderer can outlive its work set. Only these orphaned batches need a
	// separate zero-count pass. Every other batch gets its final extent once.
	for (const auto& Pair : MassBattle.AgentRenderers)
	{
		if (IsValid(Pair.Value))
		{
			Pair.Value->RefreshOffsetCache();
		}
		// 没有活跃单位的兵种需要清空旧渲染批次。
		if (IsValid(Pair.Value) && !RenderWorkSets.Contains(Pair.Key))
		{
			for (auto& Batch : Pair.Value->SpawnedRenderBatches)
			{
				// 上帧仍有实例的批次才需通知渲染器归零。
				if (!Batch.Value.LocationArray.IsEmpty()) SetBatchFrameCount(Batch.Value, 0);
			}
		}
	}

	int32 TotalActiveCount = 0;
	for (auto& WorkSetPair : RenderWorkSets)
	{
		auto& WorkSet = WorkSetPair.Value;
		AMassBattleAgentRenderer* Renderer = MassBattle.AgentRenderers.FindRef(WorkSetPair.Key);
		const bool bHasRenderer = IsValid(Renderer);
		const int32 BatchSize = bHasRenderer ? FMath::Max(1, Renderer->RenderBatchSize) : 0;
		TArray<int32>& BatchIds = WorkSet.FrameBatchIds;
		const bool bBatchesChanged = bHasRenderer &&
			(BatchIds.Num() != Renderer->SpawnedRenderBatches.Num()
			|| BatchIds.ContainsByPredicate([Renderer](int32 Id) { return !Renderer->SpawnedRenderBatches.Contains(Id); }));
		const bool bRebuildDenseLayout = WorkSet.bLayoutDirty || bBatchesChanged
			|| WorkSet.DenseLayoutMembershipVersion != WorkSet.MembershipVersion
			|| WorkSet.DenseLayoutRenderer.Get() != Renderer || WorkSet.DenseBatchSize != BatchSize;

		// A change in another renderer only invalidates the combined handle list.
		if (OutActiveRenderEntities && !bRebuildDenseLayout)
		{
			for (int32 ProxyId : WorkSet.ActiveProxyIds)
			{
				const FMassEntityHandle Entity = ProxyPool[ProxyId].Entity;
				// 重建跨兵种集合时只收录仍在世界中的实体。
				if (MassAPI.IsValid(Entity)) OutActiveRenderEntities->Add(Entity);
			}
		}
		// 成员、渲染器或批次变化时才重排实例槽。
		if (bRebuildDenseLayout)
		{
			WorkSet.bLayoutDirty = false;
			WorkSet.DenseEntries.Reset();

			for (const int32 ProxyId : WorkSet.ActiveProxyIds)
			{
				FMassBattleFogRenderProxy& Proxy = ProxyPool[ProxyId];
				// 已离场的实体不再占用本次重排的槽位。
				if (!MassAPI.IsValid(Proxy.Entity))
				{
					continue;
				}

				Proxy.DenseBatchId = INDEX_NONE;
				Proxy.DenseInstanceId = INDEX_NONE;
				// The scheduled collection contains every active representation, while
				// this dense layout contains only the Particle VAT subset.
				if (OutActiveRenderEntities)
				{
					OutActiveRenderEntities->Add(Proxy.Entity);
				}
				// 未建立渲染器的兵种先参加注册，不预占粒子槽。
				if (!bHasRenderer)
				{
					continue;
				}
				FVisualizing* Rendering = MassAPI.GetFragmentPtr<FVisualizing>(Proxy.Entity);
				// 密集槽只分配给使用粒子表示的单位。
				if (!Rendering
					|| Rendering->CurrentRepresentation != ERepresentationMode::Particle)
				{
					continue;
				}
				WorkSet.DenseEntries.Add({ProxyId, Rendering});
			}

			BatchIds.Reset();
			// 渲染器已建立时按有效粒子数量分批。
			if (bHasRenderer)
			{
				const int32 RequiredBatchCount =
					FMath::DivideAndRoundUp(WorkSet.DenseEntries.Num(), BatchSize);
				BatchIds.Reserve(Renderer->SpawnedRenderBatches.Num());
				for (const TPair<int32, FAgentRenderBatchData>& BatchPair : Renderer->SpawnedRenderBatches)
				{
					BatchIds.Add(BatchPair.Key);
				}
				while (BatchIds.Num() < RequiredBatchCount)
				{
					const int32 NewBatchId = AddRenderBatch(Renderer);
					// 无图形输出的运行模式保留模拟单位，不分配 Niagara 批次。
					if (NewBatchId == INDEX_NONE)
					{
						// Niagara components are unavailable with rendering disabled
						// (for example -nullrhi). Keep simulation entities alive and
						// simply omit their particle representation for this frame.
						WorkSet.DenseEntries.Reset();
						WorkSet.bLayoutDirty = true; // retry when Niagara is available
						break;
					}
					BatchIds.Add(NewBatchId);
				}
				Algo::Sort(BatchIds);

				for (int32 DenseIndex = 0; DenseIndex < WorkSet.DenseEntries.Num(); ++DenseIndex)
				{
					const auto& Entry = WorkSet.DenseEntries[DenseIndex];
					FVisualizing* Rendering = Entry.Rendering;
					const int32 ProxyId = Entry.ProxyId;
					FMassBattleFogRenderProxy& Proxy = ProxyPool[ProxyId];
					const int32 BatchIndex = DenseIndex / BatchSize;
					Proxy.DenseBatchId = BatchIds[BatchIndex];
					Proxy.DenseInstanceId = DenseIndex % BatchSize;
					Rendering->RenderBatchId = Proxy.DenseBatchId;
					Rendering->InstanceId = Proxy.DenseInstanceId;
					Rendering->RendererKey = WorkSetPair.Key;
				}
			}

			// Fragment pointers are scratch only; Mass may move fragments after this frame.
			WorkSet.DenseCount = WorkSet.DenseEntries.Num();
			WorkSet.DenseEntries.Reset();
			WorkSet.DenseLayoutMembershipVersion = WorkSet.MembershipVersion;
			WorkSet.DenseLayoutRenderer = Renderer;
			WorkSet.DenseBatchSize = BatchSize;
		}

		// 尚在注册的单位计入可见数，不计入已上传粒子量。
		if (!bHasRenderer)
		{
			TotalActiveCount += WorkSet.ActiveProxyIds.Num();
			continue; // The scheduled simulation pass performs first registration.
		}

		int32 Remaining = WorkSet.DenseCount;
		for (int32 BatchId : BatchIds)
		{
			FAgentRenderBatchData& Data = Renderer->SpawnedRenderBatches.FindChecked(BatchId);
			const int32 Count = FMath::Min(Remaining, BatchSize);
			// 最后一个实例消失时仍提交一次空批次以清空旧画面。
			if (Count || !Data.LocationArray.IsEmpty()) SetBatchFrameCount(Data, Count);
			Remaining -= Count;
		}
		checkSlow(Remaining == 0);
		TotalActiveCount += WorkSet.ActiveProxyIds.Num();
	}

	CSV_CUSTOM_STAT(FogMassBattleRender, ActiveProxies, TotalActiveCount, ECsvCustomStatOp::Set);
}


void UMassBattleFogAgentRenderProcessor::Execute(FMassEntityManager& EntityManager, FMassExecutionContext& Context)
{
	// No configured scene actor means FogOfWar is logically disabled. Execute
	// MassBattleFrame's actual implementation, not a copied "full scan" branch
	// inside the fog pipeline. This keeps the no-actor map as the A/B baseline.
	UWorld* const World = Context.GetWorld();
	UMassBattleFogRenderSubsystem* FogRenderSubsystem = World->GetSubsystem<UMassBattleFogRenderSubsystem>();
	// 没有启用场景迷雾的地图由原生渲染器管理实例槽。
	if (World->GetNetMode() == NM_DedicatedServer || !FogRenderSubsystem->IsConfiguredActive())
	{
		// 切回原生渲染器时交还所有批次槽位，旧布局只需在交接时失效一次。
		if (bRenderWorkSetInitialized)
		{
			bRenderWorkSetInitialized = false;
			LastConvergenceTick = INDEX_NONE;
			for (auto& Pair : RenderWorkSets) Pair.Value.bLayoutDirty = true;
		}
		Super::Execute(EntityManager, Context);
		return;
	}

	CSV_SCOPED_TIMING_STAT(FogMassBattleRender, Processor);
	auto& MB = UMassBattleSubsystem::GetRef(this);

	// Net builds can schedule Subtick3 on a presentation-only frame. Only the
	// final simulation sub-frame may advance targets, registration, animation
	// state, or the Niagara logic-tick timestamp.
	if (!MB.IsSubFrameScheduled(ESubFrame::Subtick3)) return;
	const bool bIsSimTick = MB.IsSimulationTick();
	const int32 HealthDisplayMode = FMassBattleHealthDisplay::Mode;
	const float SimDeltaTime = MB.GetCalculatedStepTime();
	const double FogWorldTimeSeconds = World->GetTimeSeconds();
	// 只有逻辑帧会产生新的单位暴露事件。
	if (bIsSimTick)
	{
		AttackRevealQueue.Reset();
	}
	const bool bCollectVisionSources = FogRenderSubsystem->ConsumeVisionSourceCollectionRequest();
	const bool bCollectMinimapSnapshot = FogRenderSubsystem->ConsumeMinimapSnapshotCollectionRequest();
	auto& MA = UMassAPISubsystem::GetRef(this);

	auto& MS = UMassBattleAgentSubsystem::GetRef(this);
	const bool bRefreshRenderWorkSet = !bRenderWorkSetInitialized
		|| LastRenderWorkSetRevision != FogRenderSubsystem->GetRenderWorkSetRevision();
	// 移除只随新的可见性结果执行，不额外扫描。重同步倒退时从当前帧重建。
	const float Rate = FogRenderSubsystem->GetUnitVisibilityConvergenceRateHz();
	const int32 Tick = MB.GetTickCount();
	const bool bFullWorkSetConvergence = bRefreshRenderWorkSet
		&& (LastConvergenceTick == INDEX_NONE || Tick < LastConvergenceTick
			|| Rate <= 0.0f || (SimDeltaTime > 0.0f && UE::FogOfWar::CrossedSampleBoundary(
				LastConvergenceTick, Tick, SimDeltaTime, Rate)));
	CSV_CUSTOM_STAT(FogMassBattleRender, WorkSetRefresh, bRefreshRenderWorkSet ? 1 : 0, ECsvCustomStatOp::Set);
	CSV_CUSTOM_STAT(
		FogMassBattleRender,
		FullWorkSetConvergence,
		bFullWorkSetConvergence ? 1 : 0,
		ECsvCustomStatOp::Set);
	CSV_CUSTOM_STAT(
		FogMassBattleRender,
		VisionGather,
		bCollectVisionSources ? 1 : 0,
		ECsvCustomStatOp::Set);
	// 镜头或可见性结果发生改变时才更新渲染集合。
	if (bRefreshRenderWorkSet)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(FogAgentWorkSetRefresh);
		FogRenderSubsystem->PruneExpiredAttackReveals(MB.GetSimulationTime());
		RefreshActiveRenderWorkSet(
			Context,
			MA,
			MB,
			MS,
			*FogRenderSubsystem,
			bFullWorkSetConvergence,
			MB.GetSimulationTime());
		// 完整处理过离场单位后才开始下一个移除周期。
		if (bFullWorkSetConvergence)
		{
			LastConvergenceTick = Tick;
		}
	}

	const bool bRebuildActiveEntityHandles =
		CachedActiveCollectionMembershipVersion != ActiveWorkSetMembershipVersion;
	CSV_CUSTOM_STAT(
		FogMassBattleRender,
		ActiveHandleListRebuilt,
		bRebuildActiveEntityHandles ? 1 : 0,
		ECsvCustomStatOp::Set);
	// 活跃成员改变时重新收集实体句柄。
	if (bRebuildActiveEntityHandles)
	{
		ActiveRenderEntitiesScratch.Reset();
	}
	PrepareDenseRenderFrame(
		MA,
		MB,
		bRebuildActiveEntityHandles ? &ActiveRenderEntitiesScratch : nullptr);
	// 只有成员变更才替换供 Mass 分块处理的集合。
	if (bRebuildActiveEntityHandles)
	{
		*ActiveRenderEntityCollection = UE::Mass::FEntityCollection(ActiveRenderEntitiesScratch);
		CachedActiveCollectionMembershipVersion = ActiveWorkSetMembershipVersion;
	}

	// Combat simulation remains owned by MassBattle's logical processors. This
	// replacement is a presentation processor: under fog filtering it must never
	// turn a simulation sub-frame into a full render traversal. LOD, VAT state,
	// interpolation and packing therefore run only for the active work set.
	// This is O(archetype count) while valid. UE rebuilds ranges from the stored
	// handles only after an entity-order/archetype version change.
	const TConstArrayView<FMassArchetypeEntityCollection> ActiveRenderCollections =
		ActiveRenderEntityCollection->GetUpToDatePerArchetypeCollections(EntityManager);

	TArray<FAgentRenderBatchData*> AllRenderBatches;
	TMap<FAgentRenderBatchData*, int32> StableBatchIndices;
	std::atomic_bool bHasSelection = false;

	auto ProcessAgentChunk = [&, this](FMassExecutionContext& Context)
	{
		bool bChunkHasSelection = false;
		auto NumEntities = Context.GetNumEntities();
		const auto& TracingShared = Context.GetSharedFragment<FTracingShared>();


		auto LocatingList = Context.GetFragmentView<FLocating>();
		auto RotatingList = Context.GetFragmentView<FRotating>();
		auto ScalingList = Context.GetMutableFragmentView<FScaling>();
		auto ColliderList = Context.GetFragmentView<FCollider>();
		auto RenderList = Context.GetFragmentView<FVisualize>();
		const FLODShared& LODShared = Context.GetSharedFragment<FLODShared>();
		auto RenderingList = Context.GetMutableFragmentView<FVisualizing>();
		auto FogLastSeenList = Context.GetMutableFragmentView<FMassBattleFogLastSeenFragment>();
		auto AnimatingList = Context.GetMutableFragmentView<FAnimating>();

		auto FlagsList = Context.GetMutableFragmentView<FEntityFlagFragment>();
		auto DeterminismList = Context.GetMutableFragmentView<FDeterminism>();

		auto StyleTypeList = Context.GetFragmentView<FStyleType>();
		auto HealthBarList = Context.GetFragmentView<FHealthBar>();
		auto TeamList = Context.GetFragmentView<FTeam>();
		auto TextPopList = Context.GetMutableFragmentView<FTextPop>();

		const FAnimShared& Animation = Context.GetSharedFragment<FAnimShared>();
		const FMassBattleFogVisionSourceFragment* FogVisionSourcePolicy =
			Context.GetConstSharedFragmentPtr<FMassBattleFogVisionSourceFragment>();
		const EMassBattleFogVisibilityPolicy ChunkFogVisibilityPolicy = FogVisionSourcePolicy
			? FogVisionSourcePolicy->VisibilityPolicy
			: EMassBattleFogVisibilityPolicy::Standard;
		const bool bChunkHasLastSeenMemory = FogLastSeenList.Num() == NumEntities;
		auto AppearList = Context.GetFragmentView<FAppear>();
		auto AttackList = Context.GetFragmentView<FAttack>();
		auto AttackingList = Context.GetMutableFragmentView<FAttacking>();
		auto HitList = Context.GetFragmentView<FHit>();
		auto DeathList = Context.GetFragmentView<FDeath>();
		auto MoveList = Context.GetFragmentView<FMove>();
		auto MovingList = Context.GetMutableFragmentView<FMoving>();
		auto DefenceList = Context.GetFragmentView<FDefence>();
		auto DebuffingList = Context.GetFragmentView<FDebuffing>();
		auto EventList = Context.GetFragmentView<FAgentEvent>();

		const bool bChunkHasMove = !MoveList.IsEmpty() && !MovingList.IsEmpty();

		for (int32 i = 0; i < NumEntities; ++i)
		{
			//TRACE_CPUPROFILER_EVENT_SCOPE_STR("AgentRender");
			auto& Flags = FlagsList[i];
			auto& Rendering = RenderingList[i];
			// 本帧已停用的单位立即停止插值和提交。
			if (!Flags.HasFlag(ActivatedFlag))
			{
				// The slot was left free by the batch reset above. Invalidate the
				// entity-side handle so a later activation cannot alias another unit.
				Rendering.InstanceId = INDEX_NONE;
				continue;
			}

			// cached flag reads | 缓存的旗标查询

			auto Entity = Context.GetEntity(i);
			FMassBattleFogLastSeenFragment* FogLastSeen = bChunkHasLastSeenMemory
				? &FogLastSeenList[i]
				: nullptr;
			checkSlow(ProxyIdByEntityIndex.IsValidIndex(Entity.Index));
			const int32 FogProxyId = ProxyIdByEntityIndex[Entity.Index];
			checkSlow(ProxyPool.IsValidIndex(FogProxyId));
			FMassBattleFogRenderProxy& FogProxy = ProxyPool[FogProxyId];
			checkSlow(FogProxy.Entity == Entity);

			// This query is reached only through the final camera-local work set.
			const int32 TeamIndex = TeamList[i].index;
			const bool bRenderEnabled = RenderList[i].bEnable;
			const bool bFriendlyTeam = FogProxy.bFriendlyTeam;

			const bool bInAttackRevealState = Flags.HasFlag(AttackingFlag)
				&& UE::FogOfWar::Private::IsAttackRevealState(AttackingList[i].State);
			// 只记录逻辑帧中新显形的非友军单位。
			if (bIsSimTick && bInAttackRevealState && !bFriendlyTeam)
			{
				AttackRevealQueue.GetThreadBuffer().Add({ Entity, LocatingList[i].Location, TeamIndex });
			}
			const uint8 FogVisibilityState = FogProxy.FogVisibilityState;
			const bool bUseRememberedSnapshot = ChunkFogVisibilityPolicy
					== EMassBattleFogVisibilityPolicy::RememberLastSeen
				&& FogLastSeen
				&& FogLastSeen->bHasSnapshot
				&& FogVisibilityState < 3u
				&& FogRenderSubsystem->IsInsideRenderWindow(FogLastSeen->SnapshotLocation);

			// ============== SIM TICK ONLY: Handle render-state changes ==============
			if (bIsSimTick)
			{
				// Match the framework's per-instance render flags. Fog visibility does not
				// change the authored render enable state or migrate the archetype.
				if (!bRenderEnabled)
				{
					Rendering.InstanceId = INDEX_NONE;
					// 关闭单位显示时归还可换绑的模型。
					if (Rendering.bIsBindingActorSwappable
						&& (IsValid(Rendering.BindingActorPtr) || IsValid(Rendering.BindingComponentPtr)))
					{
						MS.ActorRecycleQueue.Enqueue({ Entity, DeterminismList[i].UniqueID });
					}
					// 第一次切换为隐藏状态时同步更新表现标记。
					if (!Flags.HasFlag(NotRenderingFlag))
					{
						// 移除之前占用的渲染状态。
						if (Flags.HasFlag(RenderingFlag))
						{
							Flags.ClearFlag(RenderingFlag);
						}
						Flags.SetFlag(NotRenderingFlag);
					}
					continue;
				}

				// Handle re-enabling rendering (agent was previously disabled).
				if (Flags.HasFlag(NotRenderingFlag))
				{
					// 重新显示粒子单位时恢复它的渲染标记。
					if (Rendering.CurrentRepresentation == ERepresentationMode::Particle)
					{
						Flags.SetFlag(RenderingFlag);
					}
					Flags.ClearFlag(NotRenderingFlag);
				}
			}
			else
			{
				// On non-sim frames, skip disabled entities
				if (!bRenderEnabled)
				{
					Rendering.InstanceId = INDEX_NONE;
					continue;
				}
			}

			auto& Locating = LocatingList[i];
			auto& Animating = AnimatingList[i];
			auto& Scaling = ScalingList[i];
			const uint8 StyleTableIndex = StyleTypeToTableIndex(StyleTypeList[i].Index);

			// ============== SIM TICK ONLY: Animation state machine ==============
			if (bIsSimTick && Animating.AnimState == EAnimState::Montage && !Animating.bMontageLooping)
			{
				const FPerLevelAnimState& ActiveState = Animating.TopState;
				// 非循环片段播放到末尾后退出独立动作。
				if (ActiveState.CurrentFrame2 >= ActiveState.EndFrame2)
				{
					Animating.AnimState = Animating.PreviousAnimState;
					Animating.bUpdateAnimState = true;
				}
			}

			// Get fragment references needed for both sim tick and render frame
			auto& Determinism = DeterminismList[i];
			auto& Attacking = AttackingList[i];
			auto& Appear = AppearList[i];
			auto& Attack = AttackList[i];
			auto& Hit = HitList[i];
			auto& Death = DeathList[i];
			const FMove* MoveFragPtr = bChunkHasMove ? &MoveList[i] : nullptr;
			FMoving* MovingFragPtr = bChunkHasMove ? &MovingList[i] : nullptr;
			static const FMoving DefaultStaticMoving;
			const FMoving& MovingFrag = MovingFragPtr ? *MovingFragPtr : DefaultStaticMoving;
			auto& Rotating = RotatingList[i];
			auto& Defence = DefenceList[i];
			auto& Debuffing = DebuffingList[i];


			// ============== SIM TICK ONLY: LOD Selection + Animation State Machine ==============
			if (bIsSimTick)
			{
				// 项目统一使用低模，暂时跳过多档 LOD 相机距离与屏幕占比计算，直接取 Data0
				const FLODData* SelectedLOD = (LODShared.RenderLOD.Data0.LODIndex != -1) ? &LODShared.RenderLOD.Data0 : nullptr;

				int32 CurrentLOD = 0;
				uint8 NewAnimBlendLevel = 0;
				ERepresentationMode NewRepresentation = ERepresentationMode::Particle;

				// 找到当前距离对应的层级后采用该层级的表现与混合设置。
				if (SelectedLOD)
				{
					CurrentLOD = SelectedLOD->LODIndex;
					NewAnimBlendLevel = static_cast<uint8>(SelectedLOD->DrawTier(Rendering.bLegacyRenderBands));
					NewRepresentation = Rendering.bLegacyRenderBands
						? SelectedLOD->Representation
						: FLODData::RepresentationForRenderMode(SelectedLOD->RenderMode);
					Rendering.CurrentRenderBlockId = static_cast<uint8>(FLODData::BlockIndexForRenderMode(SelectedLOD->RenderMode));
					Rendering.bRenderHidden = SelectedLOD->RenderMode == EVATRenderMode::None;
				}

				Animating.CurrentAnimBlendLevel = NewAnimBlendLevel;
				Rendering.CurrentLOD = CurrentLOD;
				const ERepresentationMode PrevRepresentation = Rendering.CurrentRepresentation;
				Rendering.CurrentRepresentation = NewRepresentation;
				// 表示方式改变会让原有粒子批次的成员改变。
				if (PrevRepresentation != NewRepresentation)
				{
					ChangedRepresentationRenderers.GetThreadBuffer().Add(FogProxy.RendererId);
				}
				// 独立模型由模型宿主管理，不占用粒子槽。
				if (Rendering.CurrentRepresentation == ERepresentationMode::Actor)
				{
					const bool bActorShouldSubmit = !bUseRememberedSnapshot;
					// 从粒子切换到模型时撤销粒子归属。
					if (Flags.HasFlag(RenderingWithParticleFlag))
					{
						Flags.ClearFlag(RenderingWithParticleFlag);
						Flags.SetFlag(RenderingWithActorFlag);
					}
					// 首次使用模型时登记当前表示方式。
					else if (!Flags.HasFlag(RenderingWithActorFlag))
					{
						Flags.SetFlag(RenderingWithActorFlag);
					}

					// 模型接管单位后释放粒子渲染标记。
					if (Flags.HasFlag(RenderingFlag))
					{
						Flags.ClearFlag(RenderingFlag);
					}
					// 实时模型首次出现或丢失绑定时请求模型宿主。
					if (bActorShouldSubmit
						&& (PrevRepresentation != ERepresentationMode::Actor
							|| !IsValid(Rendering.BindingActorPtr)
							|| !IsValid(Rendering.BindingComponentPtr)))
					{
						MS.ActorSpawnRequestQueue.Enqueue({ Entity, Determinism.UniqueID });
					}
					// 显示历史快照时归还实时模型，避免泄露当前位置。
					else if (!bActorShouldSubmit
						&& Rendering.bIsBindingActorSwappable
						&& (IsValid(Rendering.BindingActorPtr) || IsValid(Rendering.BindingComponentPtr)))
					{
						MS.ActorRecycleQueue.Enqueue({ Entity, Determinism.UniqueID });
					}
					Rendering.InstanceId = INDEX_NONE;
					continue;
				}
				else // Particle VAT
				{
					// 从模型切换至粒子时回收原来的模型。
					if (Flags.HasFlag(RenderingWithActorFlag))
					{
						Flags.ClearFlag(RenderingWithActorFlag);
						Flags.SetFlag(RenderingWithParticleFlag);
						MS.ActorRecycleQueue.Enqueue({ Entity, Determinism.UniqueID });
					}
					// 首次进入粒子表示时设置粒子归属。
					else if (!Flags.HasFlag(RenderingWithParticleFlag))
					{
						Flags.SetFlag(RenderingWithParticleFlag);
					}
				}

				// 单位退出退场状态后结束退场动画。
				if (Flags.HasFlag(DeathAnimFlag) && !Flags.HasFlag(DyingFlag)) { Flags.ClearFlag(DeathAnimFlag);}
				// 出现过程结束后交还常态动画控制权。
				if (Flags.HasFlag(AppearAnimFlag) && !Flags.HasFlag(AppearingFlag)) { Flags.ClearFlag(AppearAnimFlag);}
				// 动作结束后撤销对应的动画标记。
				if (Flags.HasFlag(AttackAnimFlag) && !Flags.HasFlag(AttackingFlag)) { Flags.ClearFlag(AttackAnimFlag);}

				// 受击动画按当前受击状态决定结束或打断其他动作。
				if (Flags.HasFlag(HitAnimFlag))
				{
					// 受击状态结束时停止受击动画。
					if (!Flags.HasFlag(BeingHitFlag)) { Flags.ClearFlag(HitAnimFlag);}
					// 前摇之外的受击可以打断当前动作表现。
					else if (Flags.HasFlag(AttackingFlag) && Attacking.State != EAttackState::PreCast) { Flags.ClearFlag(AttackAnimFlag);}
				}

				EAnimState NextAnimState = EAnimState::Idle;
				bool bForceReset = false;
				const bool bIsFirstUpdate = (Animating.PreviousAnimState == EAnimState::Dirty);

				// Spawn and logical behavior own the animation slots. Fog visibility must
				// never consume the entity's simulation RNG to choose them again.
				if (Flags.HasFlag(PauseAnimChangeFlag)) { NextAnimState = Animating.AnimState; Flags.ClearFlag(PauseAnimChangeFlag); bForceReset = true; }
				// 独立动作占用动画轨道期间不切换到基础姿态。
				else if (Animating.AnimState == EAnimState::Montage) { NextAnimState = EAnimState::Montage; }
				// 退场动作优先于普通行为。
				else if (Flags.HasFlag(DeathAnimFlag)) NextAnimState = EAnimState::Dying;
				// 入场动画完成前不切换基础移动。
				else if (Flags.HasFlag(AppearAnimFlag)) NextAnimState = EAnimState::Appearing;
				// 处于攻击动画阶段时播放相应动作片段。
				else if (Flags.HasFlag(AttackAnimFlag)) NextAnimState = EAnimState::Attacking;
				// 下落时间超过配置门槛才切换为空中姿态。
				else if (MovingFragPtr && Flags.HasFlag(FallingFlag) && MovingFrag.FallingTimer > Animation.Jump.Settings.FallingLoopDelay) NextAnimState = EAnimState::Falling;
				// 更高优先级的动作结束后显示受击反馈。
				else if (Flags.HasFlag(HitAnimFlag)) NextAnimState = EAnimState::BeingHit;
				else NextAnimState = (MoveFragPtr && MovingFrag.CurrentVelocity.Size2D() > MoveFragPtr->XY.MinInitSpeed) ? EAnimState::Move : EAnimState::Idle;

				EAnimState EffectiveAnimState = (NextAnimState == EAnimState::Move || NextAnimState == EAnimState::Idle) ? EAnimState::BS_IdleMove : NextAnimState;

				bool bGlobalStateChanged = false;

				// 初次出现、状态变化或明确要求重播时更新动画片段。
				if (Animating.AnimState != NextAnimState || bForceReset || bIsFirstUpdate)
				{
					// Match the base renderer: retain sim-selected slots across render
					// state changes; an invalid slot stays empty instead of being rerolled.

					Animating.PreviousAnimState = Animating.AnimState;
					Animating.AnimState = NextAnimState;
					Animating.bUpdateAnimState = true;
					bGlobalStateChanged = true;

					// 只有登记动画事件的实体才携带事件片段，静态展示单位不发送状态通知。
					if (!EventList.IsEmpty() && EventList[i].bEnable && EventList[i].bGenerateAnimStateChangeEvent)
					{
						FAnimStateChangeData EventData;
						EventData.SelfEntity = Entity;
						EventData.PreviousState = Animating.PreviousAnimState;
						EventData.NewState = Animating.AnimState;
						EventData.UniqueID = Determinism.UniqueID;

						// Default values for CurrentAnimInfo
						float AnimPlayRate = 1.0f;
						bool bIsLooping = false;

						auto ResolvePhaseClip = [&](EMassBattleAnimPhase Phase) -> FVector4f
						{
							const uint8 Slot = Animating.PhaseSlots.Get(Phase);
							return AnimationHelpers::GetClip(Animation, StyleTableIndex, Phase, Slot != AnimationHelpers::INVALID_ANIM_INDEX ? Slot : 0);
						};

						switch (NextAnimState)
						{
							case EAnimState::Idle:
							case EAnimState::BS_IdleMove:
								EventData.AnimData = ResolvePhaseClip(EMassBattleAnimPhase::Locomotion_Idle);
								bIsLooping = true;
								break;
							case EAnimState::Move:
								EventData.AnimData = ResolvePhaseClip(EMassBattleAnimPhase::Locomotion_Walk);
								bIsLooping = true;
								break;
							case EAnimState::Falling:
								EventData.AnimData = ResolvePhaseClip(EMassBattleAnimPhase::Jump_FallingLoop);
								bIsLooping = true;
								break;
							case EAnimState::Appearing:
								EventData.AnimData = ResolvePhaseClip(EMassBattleAnimPhase::Montage_Appear);
								bIsLooping = false;
								break;
							case EAnimState::Attacking:
								EventData.AnimData = ResolvePhaseClip(EMassBattleAnimPhase::Montage_Attack);
								bIsLooping = false;
								break;
							case EAnimState::BeingHit:
								EventData.AnimData = ResolvePhaseClip(EMassBattleAnimPhase::Montage_Hit);
								bIsLooping = false;
								break;
							case EAnimState::Dying:
								EventData.AnimData = ResolvePhaseClip(EMassBattleAnimPhase::Montage_Death);
								bIsLooping = false;
								break;
							case EAnimState::Montage:
								EventData.AnimData = ResolvePhaseClip(static_cast<EMassBattleAnimPhase>(Animating.MontagePhase));
								AnimPlayRate = Animating.MontagePlayRate;
								bIsLooping = Animating.bMontageLooping;
								break;
							default:
								break;
						}

						// Calculate progress ratio from TopState (base layer)
						float ProgressRatio = 0.0f;
						const float StartFrame = EventData.AnimData.Z;
						const float EndFrame = EventData.AnimData.W;
						// 有播放跨度的片段按当前帧计算归一化进度。
						if (EndFrame > StartFrame)
						{
							const float CurrentFrame = Animating.TopState.CurrentFrame0;
							ProgressRatio = FMath::Clamp((CurrentFrame - StartFrame) / (EndFrame - StartFrame), 0.0f, 1.0f);
						}

						// Populate CurrentAnimInfo
						EventData.CurrentAnimInfo.AnimIndex = static_cast<int32>(EventData.AnimData.X);
						EventData.CurrentAnimInfo.AnimPlayRate = AnimPlayRate;
						EventData.CurrentAnimInfo.AnimProgressRatio = ProgressRatio;
						EventData.CurrentAnimInfo.bIsLooping = bIsLooping;

						MB.OnAnimStateChangeQueue.GetThreadBuffer().Add(EventData);
					}
				}

				float AttackSpeedMultiplier = 1.0f;
				// 仅受减速效果影响的动作调整播放速度。
				if (Defence.bCanSlowATKSpeed && Flags.HasFlag(SlowingFlag))
				{
					float MaxSlowStrength = 0.f;
					Debuffing.Lock();
					for (const auto& SlowHandle : Debuffing.SlowCausers)
					{
						// 只计算仍在生效的减速来源。
						if (MA.IsValid(SlowHandle))
						{
							const float Strength = MA.GetFragment<FSlowDebuff>(SlowHandle).SlowStrength;
							MaxSlowStrength = FMath::Max(MaxSlowStrength, Strength);
						}
					}
					Debuffing.Unlock();
					const float SlowEffect = MaxSlowStrength * (1.f - Defence.SlowImmune);
					AttackSpeedMultiplier = FMath::Clamp(1.f - SlowEffect, 0.1f, 1.f);
				}

				const uint8 BakedTier = Animation.AnimBlendLevel;
				if (BakedTier > 0)
				{
					bool bReset0 = false, bReset1 = false, bReset2 = false;
					if (BakedTier == 1)
					{
						UpdateAnimBlendLevel1(Animating.TopState, Animation, Animating, StyleTableIndex, NextAnimState, Animating.bUpdateAnimState, SimDeltaTime, Appear, Attack, Hit, Death, AttackSpeedMultiplier, bReset0);
					}
					else if (BakedTier == 2)
					{
						UpdateAnimBlendLevel2(Animating.TopState, Animation, Animating, StyleTableIndex, EffectiveAnimState, Animating.bUpdateAnimState, bIsFirstUpdate, SimDeltaTime, MovingFrag, Appear, Attack, Hit, Death, AttackSpeedMultiplier, bReset1, bReset2);
					}
					else
					{
						UpdateAnimBlendLevel3(Animating.TopState, Animation, Animating, StyleTableIndex, EffectiveAnimState, bGlobalStateChanged, bIsFirstUpdate, SimDeltaTime, MovingFrag, Appear, Attack, Hit, Death, AttackSpeedMultiplier, bReset0, bReset1, bReset2);
					}

					// Capture drawn pose before advancing for GPU interpolation.
					Animating.PackSnapshot = Animating.TopState;
					Animating.bUpdateAnimState = false;
					Animating.bMontageRestart = 0;

					AdvanceFrame(Animating.TopState, 0, SimDeltaTime, Animating.SampleRate, bReset0);
					if (BakedTier >= 2)
					{
						AdvanceFrame(Animating.TopState, 1, SimDeltaTime, Animating.SampleRate, bReset1);
						AdvanceFrame(Animating.TopState, 2, SimDeltaTime, Animating.SampleRate, bReset2);
					}
				}
				else
				{
					Animating.bUpdateAnimState = false;
					Animating.bMontageRestart = 0;
				}
				Rendering.PreviousAnimBlendLevel = Animating.CurrentAnimBlendLevel;

				//TRACE_CPUPROFILER_EVENT_SCOPE_STR("RenderUpdate");
				if (!Flags.HasFlag(RenderingFlag))
				{
					RegistrationQueue.GetThreadBuffer().Add({Entity, DeterminismList[i].UniqueID});
					continue;
				}
			} // End of bIsSimTick block
			// 纯显示帧只为已注册的粒子插值。模型的创建和回收均由上面的逻辑帧处理。
			else if (Rendering.CurrentRepresentation == ERepresentationMode::Actor || !Flags.HasFlag(RenderingFlag))
			{
				Rendering.InstanceId = INDEX_NONE;
				continue;
			}

			// ============== EVERY FRAME: Render Data Packing (GPU Interpolation) ==============
			auto& HealthBar = HealthBarList[i];
			auto& TextPop = TextPopList[i];
			auto& Team = TeamList[i];

			// Registration can consume any free slot. Restore canonical ownership
			// inside the existing parallel chunk walk before writing the payload.
			Rendering.RenderBatchId = FogProxy.DenseBatchId;
			Rendering.InstanceId = FogProxy.DenseInstanceId;
			Rendering.RendererKey = FogProxy.RendererId;
			AMassBattleAgentRenderer* RendererActor = MB.AgentRenderers.FindRef(Rendering.RendererKey);
			FAgentRenderBatchData* DataPtr = IsValid(RendererActor)
				? RendererActor->SpawnedRenderBatches.Find(Rendering.RenderBatchId)
				: nullptr;
			const int32 InstanceId = Rendering.InstanceId;
			// 未拥有有效粒子槽的单位退出本轮上传并等待重新注册。
			if (UNLIKELY(!DataPtr
				|| InstanceId < 0
				|| !DataPtr->FreeSlotArray.IsValidIndex(InstanceId)
				|| !DataPtr->IsHiddenArray.IsValidIndex(InstanceId)))
			{
				Rendering.InstanceId = INDEX_NONE;
				// 只有逻辑帧可以把新实例加入注册队列。
				if (bIsSimTick)
				{
					RegistrationQueue.GetThreadBuffer().Add({Entity, DeterminismList[i].UniqueID});
				}
				continue;
			}
			FAgentRenderBatchData& Data = *DataPtr;
			Rendering.CombinationIndex = StyleTypeToCombinationRow(StyleTypeList[i].Index, Data.Combination.NumCombinations);

			// 迷雾中的记忆建筑显示最后一次可见状态。
			if (bUseRememberedSnapshot)
			{
				// Keep the stable slot but write only the last truly visible payload.
				// The live entity can continue simulating in the background without
				// leaking its position, animation, health, selection or status effects.
				TextPopList[i].TextLocationArray.Reset();
				TextPopList[i].Text_Value_Style_Scale_Offset_Array.Reset();
				Data.FreeSlotArray[InstanceId] = false;
				Data.IsHiddenArray[InstanceId] = false;
				// 预测模式对静态记忆位置提交相同的起止姿势。
				if (Data.bNewPredictionModel)
				{
					UE::FogOfWar::Private::WriteParentRelativeTransform(
						Data,
						InstanceId,
						FogLastSeen->SnapshotLocation,
						FQuat(FogLastSeen->SnapshotRotation),
						FogLastSeen->SnapshotLocation,
						FQuat(FogLastSeen->SnapshotRotation),
						FVector(FogLastSeen->SnapshotScale));
				}
				else
				{
					Data.LocationArray[InstanceId] = FogLastSeen->SnapshotLocation;
					Data.OrientationArray[InstanceId] = FogLastSeen->SnapshotRotation;
					Data.ScaleArray[InstanceId] = FogLastSeen->SnapshotScale;
				}
				Data.DynamicParams0_Array[InstanceId] = FogLastSeen->SnapshotDynamicParams0;
				const FVector3f RememberedHealth = FMassBattleHealthDisplay::Primary(HealthDisplayMode, FogLastSeen->SnapshotHealthBar);
				Data.HealthBar_Opacity_CurrentRatio_TargetRatio_Array[InstanceId] = RememberedHealth;
				if (Data.bUseHealthBarDetailsArray)
				{
					Data.HealthBarDetailsArray[InstanceId] = FVector4f(RememberedHealth.X, -1.f, 0.f, -1.f);
				}
				if (Data.bUseCustomDataArray)
				{
					Data.CustomDataArray[InstanceId] = RenderList[i].CustomData;
				}
				Data.CurrentLODArray[InstanceId] = FogLastSeen->SnapshotLOD;
				WriteFogGroupSlotIndices(Data, Rendering, InstanceId, FogProxy, StyleTypeList[i], DeterminismList[i].UniqueID);
				// 骨骼模式需要额外提交记忆姿势的动画帧。
				if (Data.bBonePipelineEnabled)
				{
					Data.BoneStateArray.Write()[InstanceId] = UE::FogOfWar::Private::MakeBoneState(
						Rendering, Animating.PackSnapshot, &FogLastSeen->SnapshotDynamicParams0);
				}
				Data.StyleArray[InstanceId] = FogLastSeen->SnapshotStyle;
				Data.VelocityArray[InstanceId] = FVector3f::ZeroVector;
				Data.AngVelArray[InstanceId] = FVector3f::ZeroVector;
				Data.InterpParamsArray[InstanceId] = FVector4f::Zero();
				Data.AnimTracksA[InstanceId] = FVector4f::Zero();
				Data.AnimTracksB[InstanceId] =
					UE::FogOfWar::Private::EncodeAnimTracksB(
						0.0f,
						false,
						false,
						false,
						true);
				Data.UniqueIDArray[InstanceId] =
					MB.MakeRenderIdentityToken(DeterminismList[i].UniqueID);

				Rendering.TargetRotation = FogLastSeen->SnapshotRotation;
				Rendering.CachedVelocity = FVector3f::ZeroVector;
				FogLastSeen->bShowingSnapshot = true;
				continue;
			}

			const bool bReturningFromRememberedSnapshot = FogLastSeen
				&& FogLastSeen->bShowingSnapshot
				&& FogVisibilityState == 3u;
			// 再次看见建筑时恢复实时姿势并结束快照显示。
			if (bReturningFromRememberedSnapshot)
			{
				FogProxy.bSnapOnNextUpdate = true;
				FogLastSeen->bShowingSnapshot = false;
			}

			FQuat AgentFacingRot = FQuat(Rotating.RotationQuat);
			const FVisualize& RenderFrag = RenderList[i];
			const FTransform3f& RenderTransform = RenderFrag.Transform;

			FTransform CombinedTransform;
			// 模型配置了显示偏移时再合成相对变换。
			if (!RendererActor->bCachedOffsetIsIdentity)
			{
				CombinedTransform = !RenderTransform.Equals(FTransform3f::Identity)
					? FTransform(RenderTransform) * RendererActor->CachedOffsetTransform
					: RendererActor->CachedOffsetTransform;
			}
			else
			{
				CombinedTransform = FTransform(RenderTransform);
			}

			const FVector AgentRenderScale = CombinedTransform.GetScale3D()
				* Scaling.Scale * FVector(Scaling.JiggleMultiplier);
			if (MoveFragPtr && MovingFragPtr)
			{
				// 仅网格倾斜时调整视觉姿势。
				if (MoveFragPtr->Tilt.TiltMode == ETiltMode::OnlyMesh)
				{
					AgentFacingRot *= FQuat(MovingFragPtr->CurrentTilt);
				}
				// 仅碰撞体倾斜时保持模型原有朝向。
				else if (MoveFragPtr->Tilt.TiltMode == ETiltMode::OnlyCollider)
				{
					AgentFacingRot *= FQuat(MovingFragPtr->CurrentTilt.Inverse());
				}
			}

			const FVector AgentRenderLocation = Locating.Location + AgentFacingRot.RotateVector(CombinedTransform.GetLocation());
			const FQuat AgentRenderRotation = CombinedTransform.GetRotation().IsIdentity()
				? AgentFacingRot
				: AgentFacingRot * CombinedTransform.GetRotation();

			// On sim tick: Update target values and cache animation params
			if (bIsSimTick)
			{
				const FQuat4f PreviousRenderRotation = Rendering.TargetRotation;
				Rendering.TargetRotation = (FQuat4f)AgentRenderRotation;
				const FQuat4f PreviousFacingRotation = Rendering.TargetFacingRotation;
				Rendering.TargetFacingRotation = FQuat4f(AgentFacingRot);

				// Cache velocity for predictive interpolation
				Rendering.CachedVelocity = MovingFragPtr ? MovingFragPtr->CurrentVelocity : FVector3f::ZeroVector;
				FQuat AngularDelta =
					Data.bNewPredictionModel
						? AgentFacingRot * FQuat(PreviousFacingRotation).Inverse()
						: AgentRenderRotation * FQuat(PreviousRenderRotation).Inverse();
				AngularDelta.EnforceShortestArcWith(FQuat::Identity);
				FVector AngularAxis(0.0, 0.0, 1.0);
				float AngularAngle = 0.0f;
				// 有角位移的单位向预测管线提供旋转增量。
				if (!AngularDelta.IsIdentity(KINDA_SMALL_NUMBER))
				{
					AngularDelta.ToAxisAndAngle(AngularAxis, AngularAngle);
				}
				const float AngularDeltaTime = SimDeltaTime > 0.0f ? SimDeltaTime : 0.001f;
				Rendering.CachedAngularVelocity =
					FVector3f(AngularAxis * (AngularAngle / AngularDeltaTime));

				// Cache animation params for GPU tracks
				const FPerLevelAnimState& ActiveState = Animating.PackSnapshot;
				Rendering.CachedPlayRate0 = ActiveState.PlayRate0;
				Rendering.CachedPlayRate1 = ActiveState.PlayRate1;
				Rendering.CachedPlayRate2 = ActiveState.PlayRate2;
				Rendering.CachedSampleRate = Animating.SampleRate;
				Rendering.CachedStartFrame0 = ActiveState.StartFrame0;
				Rendering.CachedEndFrame0 = ActiveState.EndFrame0;
				Rendering.CachedStartFrame1 = ActiveState.StartFrame1;
				Rendering.CachedEndFrame1 = ActiveState.EndFrame1;
				Rendering.CachedStartFrame2 = ActiveState.StartFrame2;
				Rendering.CachedEndFrame2 = ActiveState.EndFrame2;
				Rendering.CachedLoop0 = ActiveState.bLoop0;
				Rendering.CachedLoop1 = ActiveState.bLoop1;
				Rendering.CachedLoop2 = ActiveState.bLoop2;

				// MatFX smoothing on sim ticks
				float iceFx = AnimationHelpers::NormalizedUint8ToFloat(Animating.IceFx);
				float iceFxInterped = AnimationHelpers::NormalizedUint8ToFloat(Animating.IceFxInterped);
				Animating.IceFxInterped = AnimationHelpers::FloatToNormalizedUint8(FMath::FInterpTo(iceFxInterped, iceFx, SimDeltaTime, 5.0f));

				float fireFx = AnimationHelpers::NormalizedUint8ToFloat(Animating.FireFx);
				float fireFxInterped = AnimationHelpers::NormalizedUint8ToFloat(Animating.FireFxInterped);
				Animating.FireFxInterped = AnimationHelpers::FloatToNormalizedUint8(FMath::FInterpTo(fireFxInterped, fireFx, SimDeltaTime, 5.0f));

				float poisonFx = AnimationHelpers::NormalizedUint8ToFloat(Animating.PoisonFx);
				float poisonFxInterped = AnimationHelpers::NormalizedUint8ToFloat(Animating.PoisonFxInterped);
				Animating.PoisonFxInterped = AnimationHelpers::FloatToNormalizedUint8(FMath::FInterpTo(poisonFxInterped, poisonFx, SimDeltaTime, 5.0f));
			}

			const FVector FinalLocation = AgentRenderLocation;
			const FQuat4f FinalRotation = (FQuat4f)AgentRenderRotation;
			const FVector3f FinalScale = (FVector3f)AgentRenderScale;
			const float FinalFrame0 = Animating.PackSnapshot.CurrentFrame0;
			const float FinalFrame1 = Animating.PackSnapshot.CurrentFrame1;
			const float FinalFrame2 = Animating.PackSnapshot.CurrentFrame2;
			const uint8 FinalLerp0 = Animating.PackSnapshot.Lerp0;
			const uint8 FinalLerp1 = Animating.PackSnapshot.Lerp1;
			const uint8 FinalIceFx = Animating.IceFxInterped;
			const uint8 FinalFireFx = Animating.FireFxInterped;
			const uint8 FinalPoisonFx = Animating.PoisonFxInterped;
			const uint8 FinalHitGlow = Animating.HitGlow;
			const uint8 FinalDissolve = Animating.Dissolve;
			const bool bCanDisplayHealth = !Rendering.bHiddenLocally && !Rendering.bRenderHidden
				&& !Flags.HasFlag(DyingFlag) && !Flags.HasFlag(static_cast<EEntityFlags>(EBattleFlags::PendingDestroy));
			const FVector3f HealthSnapshot = FMassBattleHealthDisplay::Snapshot(HealthBar, bCanDisplayHealth);

			// Pack render data
			const bool bBeingSelect = Flags.HasFlag(BeingSelectFlag);
			const bool bSelected = Flags.HasFlag(SelectedFlag);
			bChunkHasSelection |= bSelected;
			float PackedTeamDissolve = EncodeDynamicParams0(Rendering.MaterialTeamIndex(Team.index), FinalDissolve, Rendering.CurrentLOD, /*bDrawLOD=*/false, bBeingSelect, bSelected, Rendering.bSpriteFlipU);
			float PackedFrames01 = EncodeFrames01(FinalFrame0, FinalFrame1);
			float PackedData2 = EncodeFrame2AndLerps(static_cast<uint16>(FinalFrame2), FinalLerp0, FinalLerp1);
			float MatFx = EncodeStatusEffects(FinalHitGlow, FinalIceFx, FinalFireFx, FinalPoisonFx);
			FVector4f DynamicParams0 = FVector4f(PackedFrames01, PackedData2, MatFx, PackedTeamDissolve);

			// 收到新的飘字位置和样式后一次性交付给当前批次。
			if (UNLIKELY(!TextPop.TextLocationArray.IsEmpty() && !TextPop.Text_Value_Style_Scale_Offset_Array.IsEmpty()))
			{
				Data.TextData.Lock();
				Data.TextData.Text_Location_Array.Append(TextPop.TextLocationArray);
				Data.TextData.Text_Value_Style_Scale_Offset_Array.Append(TextPop.Text_Value_Style_Scale_Offset_Array);
				Data.TextData.Unlock();

				TextPop.TextLocationArray.Reset();
				TextPop.Text_Value_Style_Scale_Offset_Array.Reset();
			}
			Data.FreeSlotArray[InstanceId] = false;
			Data.IsHiddenArray[InstanceId] = false;
			const int32 IdentityToken = MB.MakeRenderIdentityToken(DeterminismList[i].UniqueID);
			if (FogProxy.bSnapOnNextUpdate)
			{
				Data.UniqueIDArray[InstanceId] = IdentityToken ^ UE::FogOfWar::Private::TokenFlipBit;
				FogProxy.bSnapOnNextUpdate = false;
			}
			else
			{
				Data.UniqueIDArray[InstanceId] = IdentityToken;
			}
			// 预测模式把逻辑步的起止变换交给渲染端。
			if (Data.bNewPredictionModel)
			{
				UE::FogOfWar::Private::WriteParentRelativeTransform(
					Data,
					InstanceId,
					Locating.Location,
					AgentFacingRot,
					AgentRenderLocation,
					AgentRenderRotation,
					AgentRenderScale);
			}
			else
			{
				Data.LocationArray[InstanceId] = FinalLocation;
				Data.OrientationArray[InstanceId] = FinalRotation;
				Data.ScaleArray[InstanceId] = FinalScale;
			}
			Data.DynamicParams0_Array[InstanceId] = DynamicParams0;
			if (Data.bUseHealthBarDetailsArray)
			{
				const FMassBattleHealthBarRows Rows = FMassBattleHealthDisplay::WithDetails(
					HealthDisplayMode, Rendering, HealthBar, bCanDisplayHealth, bSelected);
				Data.HealthBar_Opacity_CurrentRatio_TargetRatio_Array[InstanceId] = Rows.OpacityCurrentTarget;
				Data.HealthBarDetailsArray[InstanceId] = Rows.Details;
			}
			else
			{
				Data.HealthBar_Opacity_CurrentRatio_TargetRatio_Array[InstanceId] = FMassBattleHealthDisplay::Primary(HealthDisplayMode, HealthSnapshot);
			}
			if (Data.bUseCustomDataArray)
			{
				Data.CustomDataArray[InstanceId] = RenderFrag.CustomData;
			}
			Data.CurrentLODArray[InstanceId] = UE::FogOfWar::Private::MakeMeshIndex(Rendering, Data.Combination.NumCombinations);
			WriteFogGroupSlotIndices(Data, Rendering, InstanceId, FogProxy, StyleTypeList[i], DeterminismList[i].UniqueID);
			Data.StyleArray[InstanceId] = StyleTypeList[i].Index;
			Data.VelocityArray[InstanceId] = Rendering.CachedVelocity;
			Data.AngVelArray[InstanceId] = Rendering.CachedAngularVelocity;
			Data.InterpParamsArray[InstanceId] = UE::FogOfWar::Private::PackAgentPrediction(RenderFrag);
			const float CachedSampleRate = static_cast<float>(Rendering.CachedSampleRate);
			Data.AnimTracksA[InstanceId] =
				UE::FogOfWar::Private::EncodeAnimTracksA(
					Rendering.CachedStartFrame0,
					Rendering.CachedEndFrame0,
					Rendering.CachedStartFrame1,
					Rendering.CachedEndFrame1,
					Rendering.CachedStartFrame2,
					Rendering.CachedEndFrame2,
					Rendering.CachedPlayRate0 * CachedSampleRate,
					Rendering.CachedPlayRate1 * CachedSampleRate);
			Data.AnimTracksB[InstanceId] =
				UE::FogOfWar::Private::EncodeAnimTracksB(
					Rendering.CachedPlayRate2 * CachedSampleRate,
					Rendering.CachedLoop0,
					Rendering.CachedLoop1,
					Rendering.CachedLoop2,
					Rendering.bNoFrameExtrap);
			// 骨骼管线需要同步当前动画混合状态。
			if (Data.bBonePipelineEnabled)
			{
				Data.BoneStateArray.Write()[InstanceId] = UE::FogOfWar::Private::MakeBoneState(Rendering, Animating.PackSnapshot);
			}

			// 仅在真正可见时更新建筑记忆，短暂显形不会刷新记忆。
			if (ChunkFogVisibilityPolicy == EMassBattleFogVisibilityPolicy::RememberLastSeen
				&& FogLastSeen
				&& FogVisibilityState == 3u)
			{
				FogLastSeen->bHasSnapshot = true;
				FogLastSeen->bShowingSnapshot = false;
				FogLastSeen->SnapshotLocation = FinalLocation;
				FogLastSeen->SnapshotRotation = FinalRotation;
				FogLastSeen->SnapshotScale = FinalScale;
				FogLastSeen->SnapshotDynamicParams0 = DynamicParams0;
				// A last-seen building remembers its appearance, never a local selection.
				FogLastSeen->SnapshotDynamicParams0.W = EncodeDynamicParams0(Rendering.MaterialTeamIndex(Team.index),
					FinalDissolve, Rendering.CurrentLOD, false, false, false, Rendering.bSpriteFlipU);
				FogLastSeen->SnapshotHealthBar = HealthSnapshot;
				FogLastSeen->SnapshotLOD = UE::FogOfWar::Private::MakeMeshIndex(Rendering, Data.Combination.NumCombinations);
				FogLastSeen->SnapshotStyle = StyleTypeList[i].Index;
			}
		}
		if (bChunkHasSelection) bHasSelection.store(true, std::memory_order_relaxed);
	};

	{
		TRACE_CPUPROFILER_EVENT_SCOPE(FogAgentEntityRenderUpdate);
		// 只有活跃集合含单位时才派发动画与渲染任务。
		if (!ActiveRenderCollections.IsEmpty())
		{
			// 按渲染器并行设置选择串行处理或分块派发。
			if constexpr (!MBParallelToggle::RenderProcessor || MBParallelToggle::ForceAllSingleThread)
			{
				EntityQuery.ForEachEntityChunkInCollections(ActiveRenderCollections, Context, ProcessAgentChunk);
			}
			else
			{
				EntityQuery.CacheArchetypes();
				EntityQuery.ParallelForEachEntityChunkInCollection(
					ActiveRenderCollections,
					Context,
					ProcessAgentChunk,
					FMassEntityQuery::EParallelExecutionFlags::AutoBalance);
			}
		}
	}

	ChangedRepresentationRenderers.Merge();
	for (const auto& RendererKey : ChangedRepresentationRenderers.Items)
	{
		RenderWorkSets.FindChecked(RendererKey).bLayoutDirty = true;
	}
	ChangedRepresentationRenderers.Reset();
	RegistrationQueue.Merge();
	// 只有逻辑帧产生新的攻击暴露，先提交再合成同帧的小地图。
	if (bIsSimTick)
	{
		AttackRevealQueue.Merge();
		FogRenderSubsystem->NotifyAttackReveals(AttackRevealQueue.Items, MB.GetSimulationTime());
	}

	// 仅场景刷新时直接使用本逻辑帧的紧凑位置表。小地图刷新时在同一遍 Mass 遍历中取视野。
	TArray<FVector4f> Samples;
	const bool bGatherScene = bCollectVisionSources && (bCollectMinimapSnapshot
		|| !FogRenderSubsystem->SampleWorldVision || !FogRenderSubsystem->SampleWorldVision(*FogRenderSubsystem, Samples));
	// 小地图需要全图位置，独立运行或没有当前帧位置表的场景也从这里取得视野。
	if (bCollectMinimapSnapshot || bGatherScene)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(FogAgentMapSnapshot);
		const bool bThisSnapshotCombatWhite = bMinimapCombatFlashWhite;
		MBForEachEntityChunk<MBParallelToggle::RenderProcessor>(
			MapSnapshotQuery,
			Context,
			[&, this, bThisSnapshotCombatWhite](FMassExecutionContext& MinimapContext)
			{
				const int32 NumEntities = MinimapContext.GetNumEntities();
				const auto Flags = MinimapContext.GetFragmentView<FEntityFlagFragment>();
				const auto Teams = MinimapContext.GetFragmentView<FTeam>();
				const auto Locations = MinimapContext.GetFragmentView<FLocating>();
				const auto LastSeen = MinimapContext.GetFragmentView<FMassBattleFogLastSeenFragment>();
				const FMassBattleFogVisionSourceFragment* FogPolicy =
					MinimapContext.GetConstSharedFragmentPtr<FMassBattleFogVisionSourceFragment>();
				const bool bProvidesVision = !FogPolicy || FogPolicy->bProvidesVision;
				const EMassBattleFogVisibilityPolicy VisibilityPolicy = FogPolicy
					? FogPolicy->VisibilityPolicy
					: EMassBattleFogVisibilityPolicy::Standard;
				const bool bHasLastSeen = LastSeen.Num() == NumEntities;

				const auto Motion = MinimapContext.GetFragmentView<FMoving>();
				const bool bSceneSources = bGatherScene && bProvidesVision
					&& !MinimapContext.GetFragmentView<FVisualize>().IsEmpty()
					&& !MinimapContext.GetFragmentView<FSubType>().IsEmpty()
					&& !MinimapContext.GetFragmentView<FAttacking>().IsEmpty();
				auto& Slot = MapWorkers.GetThreadBuffer();
				Slot.SetNum(1);
				FMapWorker& Local = Slot[0];

				for (int32 Index = 0; Index < NumEntities; ++Index)
				{
					// 停用的实体不参与小地图显示及视野提供。
					if (!Flags[Index].HasFlag(ActivatedFlag))
					{
						continue;
					}

					const int32 TeamIndex = Teams[Index].index;
					const FVector& Location = Locations[Index].Location;
					const bool bFriendly = FogRenderSubsystem->IsFriendlyTeam(TeamIndex);
					// 场景只接收视窗内仍在提供视野的本方及盟军，移除中的实体不再开雾。
					if (bSceneSources && bFriendly && !Flags[Index].HasFlag(DyingFlag)
						&& !Flags[Index].HasFlag(static_cast<EEntityFlags>(EBattleFlags::PendingDestroy))
						&& FogRenderSubsystem->ShouldCollectVisionSource(Location))
					{
						const FVector3f V = Motion.IsEmpty() ? FVector3f::ZeroVector : Motion[Index].CurrentVelocity;
						Local.SceneSamples.Emplace(float(Location.X), float(Location.Y), V.X, V.Y);
					}
					// 场景单独采样的帧不编码小地图图标。
					if (!bCollectMinimapSnapshot) continue;
					const bool bAttacked = bThisSnapshotCombatWhite
						&& (Flags[Index].HasFlag(BeingHitFlag)
							|| Flags[Index].HasFlag(HitAnimFlag));
					// Reuse the authoritative selection state exactly as it already exists.
					// The minimap adds only a presentation bit; it introduces no new sync data.
					const bool bSelected = TeamIndex == FogRenderSubsystem->GetLocalPlayerTeamIndex()
						&& Flags[Index].HasFlag(SelectedFlag);
					const bool bAlwaysFogVisible =
						VisibilityPolicy == EMassBattleFogVisibilityPolicy::AlwaysFogVisible;
					const FVector4f MinimapUnit(
						static_cast<float>(Location.X),
						static_cast<float>(Location.Y),
						static_cast<float>(Location.Z),
						UE::FogOfWar::Private::EncodeMinimapUnitState(
							TeamIndex,
							bAttacked,
							bSelected,
							bAlwaysFogVisible));
					// 非友军图标受迷雾控制，不能写入友军视野。
					if (!bFriendly)
					{
						Local.OtherMarkers.Add(MinimapUnit);
						// 常亮单位在深雾中仍显示当前位置。
						if (bAlwaysFogVisible)
						{
							Local.FogVisible.Add(MinimapUnit);
						}
						// 已探索建筑只显示最后记录的位置。
						else if (VisibilityPolicy == EMassBattleFogVisibilityPolicy::RememberLastSeen
							&& bHasLastSeen && LastSeen[Index].bHasSnapshot)
						{
							const FVector& Snapshot = LastSeen[Index].SnapshotLocation;
							Local.FogVisible.Add(FVector4f(
								static_cast<float>(Snapshot.X),
								static_cast<float>(Snapshot.Y),
								static_cast<float>(Snapshot.Z),
								UE::FogOfWar::Private::EncodeMinimapUnitState(
									TeamIndex,
									false,
									false,
									false)));
						}
					}
					// 能开雾的友军排在图标数组前段，供视野绘制使用。
					else if (bProvidesVision)
					{
						Local.VisionSources.Add(MinimapUnit);
					}
					else
					{
						Local.FriendlyMarkers.Add(MinimapUnit);
					}
				}
			},
			FMassEntityQuery::EParallelExecutionFlags::AutoBalance);
		MapWorkers.Merge();
		auto Count = [this](auto Field)
		{
			int32 Total = 0;
			for (const FMapWorker& Worker : MapWorkers.Items) Total += (Worker.*Field).Num();
			return Total;
		};
		auto Append = [this](TArray<FVector4f>& Dest, auto Field)
		{
			for (FMapWorker& Worker : MapWorkers.Items) Dest.Append(MoveTemp(Worker.*Field));
		};
		// 同帧采集的视野直接转交场景，无需再遍历热数据表。
		if (bGatherScene)
		{
			Samples.Reserve(Count(&FMapWorker::SceneSamples));
			Append(Samples, &FMapWorker::SceneSamples);
		}
		// 只有小地图刷新才合并全图图标并推进闪烁相位。
		if (bCollectMinimapSnapshot)
		{
			auto Snapshot = MakeShared<FMassBattleMinimapSnapshot, ESPMode::ThreadSafe>();
			Snapshot->VisionSourceCount = Count(&FMapWorker::VisionSources);
			Snapshot->Units.Reserve(Snapshot->VisionSourceCount + Count(&FMapWorker::FriendlyMarkers)
				+ Count(&FMapWorker::OtherMarkers));
			Append(Snapshot->Units, &FMapWorker::VisionSources);
			Append(Snapshot->Units, &FMapWorker::FriendlyMarkers);
			Append(Snapshot->Units, &FMapWorker::OtherMarkers);
			Snapshot->FogVisibleMarkers.Reserve(Count(&FMapWorker::FogVisible));
			Append(Snapshot->FogVisibleMarkers, &FMapWorker::FogVisible);
			FogRenderSubsystem->AppendAttackRevealMarkers(MB.GetSimulationTime(), Snapshot->FogVisibleMarkers);
			CSV_CUSTOM_STAT(FogMassBattleRender, MinimapSnapshotAgents, Snapshot->Units.Num(), ECsvCustomStatOp::Set);
			FogRenderSubsystem->OnMinimapSnapshotReady.Broadcast(Snapshot);
			bMinimapCombatFlashWhite = !bMinimapCombatFlashWhite;
		}
	}

	// 即使没有友方视野也要交付空帧，清除上一帧残留的开雾区域。
	if (bCollectVisionSources)
	{
		CSV_CUSTOM_STAT(FogMassBattleRender, VisionSources, Samples.Num(), ECsvCustomStatOp::Set);
		FogRenderSubsystem->OnVisionSourcesReady.ExecuteIfBound(MoveTemp(Samples), FogWorldTimeSeconds);
	}

	// Dense mode already owns the exact frame extent. Build a free-slot list only
	// when a simulation tick actually has first-time registrations.
	const bool bNeedsRegistrationSlots = bIsSimTick && !RegistrationQueue.Items.IsEmpty();
	TArray<TArray<int32>> AvailableFreeSlots;
	// 有新注册的粒子时才构建可复用槽位列表。
	if (bNeedsRegistrationSlots)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(FogAgentRegistrationBatchIndex);
		for (const auto& Pair : MB.AgentRenderers)
		{
			// 已离开关卡的渲染器不再提供实例槽位。
			if (!IsValid(Pair.Value))
			{
				continue;
			}
			for (auto& BatchPair : Pair.Value->SpawnedRenderBatches)
			{
				FAgentRenderBatchData* BatchData = &BatchPair.Value;
				const int32 BatchIndex = AllRenderBatches.Add(BatchData);
				StableBatchIndices.Add(BatchData, BatchIndex);
			}
		}
		AvailableFreeSlots.SetNum(AllRenderBatches.Num());
	}
	MBParallelFor<MBParallelToggle::RenderProcessor_Batches>(AllRenderBatches.Num(), [&](int32 BatchIndex)
	{
		FAgentRenderBatchData* Data = AllRenderBatches[BatchIndex];
		const int32 NumSlots = Data->FreeSlotArray.Num();
		// Only first registration/representation transitions need a free-list.
		// Build it once per batch instead of calling Find/Contains for every unit
		// (which becomes quadratic on camera jumps).
		if (bNeedsRegistrationSlots)
		{
			TArray<int32>& FreeSlots = AvailableFreeSlots[BatchIndex];
			for (int32 SlotIndex = 0; SlotIndex < NumSlots; ++SlotIndex)
			{
				// 只有未被密集布局占用的槽位可用于新增单位。
				if (Data->FreeSlotArray[SlotIndex])
				{
					FreeSlots.Add(SlotIndex);
				}
			}
		}
	});

	// ============== SIM TICK ONLY: Entity Registration ==============
	if (bIsSimTick)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(FogAgentEntityRegistration);
		// 确定性模式按单位稳定编号分配新实例。
		if (MB.bDeterministic)
		{
			RegistrationQueue.Items.Sort([](const FRegistration& L, const FRegistration& R)
			{
				return L.UniqueID < R.UniqueID;
			});
		}

		for (const FRegistration& Registration : RegistrationQueue.Items)
		{
			const FMassEntityHandle EntityToRegister = Registration.Entity;
			auto& PendingRendering = MA.GetFragmentRef<FVisualizing>(EntityToRegister);
			// 当前已改为独立模型表示的实体不再注册粒子。
			if (PendingRendering.CurrentRepresentation != ERepresentationMode::Particle) continue;

			auto& StyleType = MA.GetFragmentRef<FStyleType>(EntityToRegister);
			const auto& Render = MA.GetFragmentRef<FVisualize>(EntityToRegister);
			auto& Rendering = PendingRendering;
			auto& Flags = MA.GetFragmentRef<FEntityFlagFragment>(EntityToRegister);
			auto& Locating = MA.GetFragmentRef<FLocating>(EntityToRegister);
			auto& Rotating = MA.GetFragmentRef<FRotating>(EntityToRegister);
			auto& Scaling = MA.GetFragmentRef<FScaling>(EntityToRegister);
			auto& Animating = MA.GetFragmentRef<FAnimating>(EntityToRegister);
			auto& HealthBar = MA.GetFragmentRef<FHealthBar>(EntityToRegister);
			auto& Team = MA.GetFragmentRef<FTeam>(EntityToRegister);
			// 静态建筑实体不携带 FMove / FMoving，使用 GetFragmentPtr 安全回退到静态默认零值
			static const FMove GDefaultStaticMove{};
			static const FMoving GDefaultStaticMoving{};
			const FMove* MovePtr = MA.GetFragmentPtr<FMove>(EntityToRegister);
			const FMoving* MovingPtr = MA.GetFragmentPtr<FMoving>(EntityToRegister);
			const FMove& Move = MovePtr ? *MovePtr : GDefaultStaticMove;
			const FMoving& Moving = MovingPtr ? *MovingPtr : GDefaultStaticMoving;
			const FDeterminism& Determinism =
				MA.GetFragmentRef<FDeterminism>(EntityToRegister);
			const int32 AgentUniqueID =
				MB.MakeRenderIdentityToken(Determinism.UniqueID);
			const FMassBattleFogVisionSourceFragment* RegisterFogPolicy =
				MA.GetConstSharedFragmentPtr<FMassBattleFogVisionSourceFragment>(EntityToRegister);
			FMassBattleFogLastSeenFragment* RegisterLastSeen =
				MA.GetFragmentPtr<FMassBattleFogLastSeenFragment>(EntityToRegister);
			const EMassBattleFogVisibilityPolicy RegisterVisibilityPolicy = RegisterFogPolicy
				? RegisterFogPolicy->VisibilityPolicy
				: EMassBattleFogVisibilityPolicy::Standard;
			checkSlow(ProxyIdByEntityIndex.IsValidIndex(EntityToRegister.Index));
			const int32 RegisterProxyId = ProxyIdByEntityIndex[EntityToRegister.Index];
			checkSlow(ProxyPool.IsValidIndex(RegisterProxyId));
			FMassBattleFogRenderProxy& RegisterProxy = ProxyPool[RegisterProxyId];
			checkSlow(RegisterProxy.Entity == EntityToRegister);
			const uint8 RegistrationFogState = RegisterProxy.FogVisibilityState;
			const bool bRegisterRememberedSnapshot = RegisterVisibilityPolicy
					== EMassBattleFogVisibilityPolicy::RememberLastSeen
				&& RegisterLastSeen
				&& RegisterLastSeen->bHasSnapshot
				&& RegistrationFogState < 3u
				&& FogRenderSubsystem->IsInsideRenderWindow(RegisterLastSeen->SnapshotLocation);

			TObjectPtr<AMassBattleAgentRenderer> RendererActor;
			const int32 RendererId = RegisterProxy.RendererId;
			if (AMassBattleAgentRenderer* ExistingRenderer = MB.AgentRenderers.FindRef(RendererId);
				IsValid(ExistingRenderer))
			{
				RendererActor = ExistingRenderer;
			}
			else
			{
				MB.AgentRenderers.Remove(RendererId);
				const TSoftClassPtr<AMassBattleAgentRenderer> RequestedClass(RegisterProxy.RendererClass);
				TSubclassOf<AMassBattleAgentRenderer> RendererClass = RequestedClass.Get();
				// 渲染类异步加载期间单位尚无可创建的模型。
				if (!IsValid(RendererClass))
				{
					QueueRendererClassLoad(RequestedClass);
					continue;
				}

				FActorSpawnParameters SpawnParams;
				SpawnParams.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
				RendererActor = World->SpawnActor<AMassBattleAgentRenderer>(RendererClass, FTransform::Identity, SpawnParams);

				// 当前世界不能生成渲染器时不注册本批粒子。
				if (!IsValid(RendererActor)) continue;
				RendererActor->SubType.Index = RegisterProxy.SubTypeIndex;
				RendererActor->RefreshOffsetCache();
				MB.AgentRenderers.Add(RendererId, RendererActor);
				UE_LOG(LogFogOfWar, Display,
					TEXT("Mass presentation renderer created: id=%d subtype=%d class=%s"),
					RendererId,
					RegisterProxy.SubTypeIndex,
					*RendererClass->GetPathName());
			}

			int32 RenderBatchId = INDEX_NONE;
			for (auto& BatchPair : RendererActor->SpawnedRenderBatches)
			{
				const int32* ExistingBatchIndex = StableBatchIndices.Find(&BatchPair.Value);
				const bool bHasReusableSlot = ExistingBatchIndex
					&& AvailableFreeSlots.IsValidIndex(*ExistingBatchIndex)
					&& !AvailableFreeSlots[*ExistingBatchIndex].IsEmpty();
				// 有闲置槽或剩余容量的批次优先于新建批次。
				if (bHasReusableSlot
					|| BatchPair.Value.FreeSlotArray.Num() < RendererActor->RenderBatchSize)
				{
					RenderBatchId = BatchPair.Key;
					break;
				}
			}

			// 现有批次均已满时创建下一批。
			if (RenderBatchId == INDEX_NONE) RenderBatchId = AddRenderBatch(RendererActor);
			// 未能创建图形批次时不为该单位分配实例。
			if (RenderBatchId == INDEX_NONE)
			{
				continue;
			}
			auto& Data = RendererActor->SpawnedRenderBatches.FindChecked(RenderBatchId);
			Data.BoneStateArray.BeginPack();
			Rendering.CombinationIndex = StyleTypeToCombinationRow(StyleType.Index, Data.Combination.NumCombinations);
			int32 NewInstanceId = INDEX_NONE;
			// 已有批次优先取回本轮释放的槽位。
			if (const int32* ExistingBatchIndex = StableBatchIndices.Find(&Data);
				ExistingBatchIndex
				&& AvailableFreeSlots.IsValidIndex(*ExistingBatchIndex)
				&& !AvailableFreeSlots[*ExistingBatchIndex].IsEmpty())
			{
				NewInstanceId = AvailableFreeSlots[*ExistingBatchIndex].Pop(EAllowShrinking::No);
			}

			const FTransform3f& RenderTransform = Render.Transform;

			// Combine transforms with identity checks for performance
			FTransform CombinedTransform;
			// 渲染器偏移需要叠加在单位原点上。
			if (!RendererActor->bCachedOffsetIsIdentity)
			{
				CombinedTransform = !RenderTransform.Equals(FTransform3f::Identity)
					? FTransform(RenderTransform) * RendererActor->CachedOffsetTransform
					: RendererActor->CachedOffsetTransform;
			}
			else
			{
				CombinedTransform = FTransform(RenderTransform);
			}

			FVector AgentRenderScale = CombinedTransform.GetScale3D() * Scaling.Scale * (FVector)Scaling.JiggleMultiplier;
			FQuat AgentFacingRot = (FQuat)Rotating.RotationQuat;

			// Apply Mesh Tilt
			if (Move.Tilt.TiltMode == ETiltMode::OnlyMesh)
			{
				AgentFacingRot = AgentFacingRot * (FQuat)Moving.CurrentTilt;
			}
			// 只有碰撞体倾斜时不将倾斜传给模型。
			else if (Move.Tilt.TiltMode == ETiltMode::OnlyCollider)
			{
				AgentFacingRot = AgentFacingRot * (FQuat)Moving.CurrentTilt.Inverse();
			}

			const FVector AgentRenderLocation = Locating.Location + AgentFacingRot.RotateVector(CombinedTransform.GetLocation());

			FQuat AgentRenderRotation = CombinedTransform.GetRotation().IsIdentity() ? AgentFacingRot : (AgentFacingRot * CombinedTransform.GetRotation());
			FTransform EntityTransform(AgentRenderRotation, AgentRenderLocation, AgentRenderScale);

			const bool bBeingSelect = Flags.HasFlag(BeingSelectFlag);
			const bool bSelected = Flags.HasFlag(SelectedFlag);
			if (bSelected && !bRegisterRememberedSnapshot) bHasSelection.store(true, std::memory_order_relaxed);
			float PackedTeamDissolve = EncodeDynamicParams0(Rendering.MaterialTeamIndex(Team.index), Animating.Dissolve, Rendering.CurrentLOD, /*bDrawLOD=*/false, bBeingSelect, bSelected, Rendering.bSpriteFlipU);
			float PackedFrames01 = EncodeFrames01(static_cast<float>(Animating.PackSnapshot.CurrentFrame0), static_cast<float>(Animating.PackSnapshot.CurrentFrame1));
			float PackedData2 = EncodeFrame2AndLerps(static_cast<uint16>(Animating.PackSnapshot.CurrentFrame2), Animating.PackSnapshot.Lerp0, Animating.PackSnapshot.Lerp1);
			float MatFx = EncodeStatusEffects(Animating.HitGlow, Animating.IceFxInterped, Animating.FireFxInterped, Animating.PoisonFxInterped);
			FVector4f DynamicParams0 = FVector4f(PackedFrames01, PackedData2, MatFx, PackedTeamDissolve);
			const FVector SlotLocation = bRegisterRememberedSnapshot
				? RegisterLastSeen->SnapshotLocation
				: EntityTransform.GetLocation();
			const FQuat4f SlotRotation = bRegisterRememberedSnapshot
				? RegisterLastSeen->SnapshotRotation
				: FQuat4f(EntityTransform.GetRotation());
			const FVector3f SlotScale = bRegisterRememberedSnapshot
				? RegisterLastSeen->SnapshotScale
				: FVector3f(EntityTransform.GetScale3D());
			const FVector4f SlotDynamicParams = bRegisterRememberedSnapshot
				? RegisterLastSeen->SnapshotDynamicParams0
				: DynamicParams0;
			const FVector3f SlotHealthBar = FMassBattleHealthDisplay::Primary(HealthDisplayMode, bRegisterRememberedSnapshot
				? RegisterLastSeen->SnapshotHealthBar
				: FMassBattleHealthDisplay::Snapshot(HealthBar, !Rendering.bHiddenLocally && !Rendering.bRenderHidden
					&& !Flags.HasFlag(DyingFlag) && !Flags.HasFlag(static_cast<EEntityFlags>(EBattleFlags::PendingDestroy))));
			const int32 SlotLOD = bRegisterRememberedSnapshot
				? RegisterLastSeen->SnapshotLOD
				: UE::FogOfWar::Private::MakeMeshIndex(Rendering, Data.Combination.NumCombinations);
			const int32 SlotStyle = bRegisterRememberedSnapshot
				? RegisterLastSeen->SnapshotStyle
				: StyleType.Index;

			// 没有空闲槽位时将新实例追加到批次末尾。
			if (NewInstanceId == INDEX_NONE)
			{
				NewInstanceId = Data.FreeSlotArray.Add(false);
				Data.IsHiddenArray.Add(false);
				Data.CoolDowns.Emplace(RendererActor->PoollingCoolDown);
				Data.LocationArray.AddDefaulted();
				Data.OrientationArray.AddDefaulted();
				Data.ScaleArray.AddDefaulted();
				Data.DynamicParams0_Array.AddDefaulted();
				Data.HealthBar_Opacity_CurrentRatio_TargetRatio_Array.AddDefaulted();
				if (Data.bUseHealthBarDetailsArray) Data.HealthBarDetailsArray.Add(FVector4f(0.f, -1.f, 0.f, -1.f));
				Data.CurrentLODArray.AddDefaulted();
				Data.StyleArray.AddDefaulted();
				Data.VelocityArray.AddDefaulted();
				Data.AngVelArray.AddDefaulted();
				Data.InterpParamsArray.AddDefaulted();
				Data.AnimTracksA.AddDefaulted();
				Data.AnimTracksB.AddDefaulted();
				Data.UniqueIDArray.AddDefaulted();
				Data.BoneStateArray.Write().AddDefaulted();
				Data.TokenFlipUntilFrameArray.AddDefaulted();
				Data.RelLocArray.AddDefaulted();
				Data.RelRotArray.AddDefaulted();
				Data.RelScaleArray.AddDefaulted();
				Data.RagdollIndexBySlot.Add(INDEX_NONE);
				Data.RagdollIntentBySlot.Add(0);
				Data.RagdollInputs.Add(FRagdollSlotInput());
				Data.RagdollConsumedBySlot.Add(0);
				Data.LiveMeshBySlot.Add(0);
				Data.LiveCapsuleBySlot.AddDefaulted();
				Data.RagdollCollisionBySlot.Add(0);
			}
			else
			{
				Data.FreeSlotArray[NewInstanceId] = false;
				Data.IsHiddenArray[NewInstanceId] = false;
				Data.CoolDowns[NewInstanceId] =
					FMassBattleSlotCooldown(RendererActor->PoollingCoolDown);
			}
			Data.RegisterCustomData(NewInstanceId, Render.CustomData);

			// 在迷雾中首次注册的已探索建筑用保存的姿态起步。
			if (bRegisterRememberedSnapshot)
			{
				// 预测模式以记忆姿势同时初始化前后两帧。
				if (Data.bNewPredictionModel)
				{
					UE::FogOfWar::Private::WriteParentRelativeTransform(
						Data,
						NewInstanceId,
						SlotLocation,
						FQuat(SlotRotation),
						SlotLocation,
						FQuat(SlotRotation),
						FVector(SlotScale));
				}
				else
				{
					Data.LocationArray[NewInstanceId] = SlotLocation;
					Data.OrientationArray[NewInstanceId] = SlotRotation;
					Data.ScaleArray[NewInstanceId] = SlotScale;
				}
			}
			// 实时单位的预测数据由首次注册的变换初始化。
			else if (Data.bNewPredictionModel)
			{
				UE::FogOfWar::Private::WriteParentRelativeTransform(
					Data,
					NewInstanceId,
					Locating.Location,
					AgentFacingRot,
					AgentRenderLocation,
					AgentRenderRotation,
					AgentRenderScale);
			}
			else
			{
				Data.LocationArray[NewInstanceId] = SlotLocation;
				Data.OrientationArray[NewInstanceId] = SlotRotation;
				Data.ScaleArray[NewInstanceId] = SlotScale;
			}
			Data.DynamicParams0_Array[NewInstanceId] = SlotDynamicParams;
			Data.HealthBar_Opacity_CurrentRatio_TargetRatio_Array[NewInstanceId] = SlotHealthBar;
			if (Data.bUseHealthBarDetailsArray)
				Data.HealthBarDetailsArray[NewInstanceId] = FVector4f(SlotHealthBar.X, -1.f, 0.f, -1.f);
			Data.CurrentLODArray[NewInstanceId] = SlotLOD;
			WriteFogGroupSlotIndices(Data, Rendering, NewInstanceId, RegisterProxy, StyleType, Determinism.UniqueID);
			Data.StyleArray[NewInstanceId] = SlotStyle;
			Data.VelocityArray[NewInstanceId] =
				bRegisterRememberedSnapshot
					? FVector3f::ZeroVector
					: Moving.CurrentVelocity;
			Data.AngVelArray[NewInstanceId] = FVector3f::ZeroVector;
			Data.InterpParamsArray[NewInstanceId] = bRegisterRememberedSnapshot
				? FVector4f::Zero()
				: UE::FogOfWar::Private::PackAgentPrediction(Render);
			Data.AnimTracksA[NewInstanceId] = FVector4f::Zero();
			Data.AnimTracksB[NewInstanceId] = FVector4f::Zero();
			Data.UniqueIDArray[NewInstanceId] = AgentUniqueID;

			Rendering.InstanceId = NewInstanceId;
			Rendering.RenderBatchId = RenderBatchId;
			Rendering.RendererKey = RendererId;

			Rendering.TargetRotation = SlotRotation;
			Rendering.TargetFacingRotation = bRegisterRememberedSnapshot
				? SlotRotation
				: FQuat4f(AgentFacingRot);
			Rendering.CachedVelocity = bRegisterRememberedSnapshot
				? FVector3f::ZeroVector
				: Moving.CurrentVelocity;
			Rendering.CachedAngularVelocity = FVector3f::ZeroVector;

			// Cache animation params
			const FPerLevelAnimState& ActiveState = Animating.PackSnapshot;
			Rendering.CachedPlayRate0 = ActiveState.PlayRate0;
			Rendering.CachedPlayRate1 = ActiveState.PlayRate1;
			Rendering.CachedPlayRate2 = ActiveState.PlayRate2;
			Rendering.CachedSampleRate = Animating.SampleRate;
			Rendering.CachedStartFrame0 = ActiveState.StartFrame0;
			Rendering.CachedEndFrame0 = ActiveState.EndFrame0;
			Rendering.CachedStartFrame1 = ActiveState.StartFrame1;
			Rendering.CachedEndFrame1 = ActiveState.EndFrame1;
			Rendering.CachedStartFrame2 = ActiveState.StartFrame2;
			Rendering.CachedEndFrame2 = ActiveState.EndFrame2;
			Rendering.CachedLoop0 = ActiveState.bLoop0;
			Rendering.CachedLoop1 = ActiveState.bLoop1;
			Rendering.CachedLoop2 = ActiveState.bLoop2;
			const float CachedSampleRate =
				static_cast<float>(Rendering.CachedSampleRate);
			Data.AnimTracksA[NewInstanceId] =
				UE::FogOfWar::Private::EncodeAnimTracksA(
					Rendering.CachedStartFrame0,
					Rendering.CachedEndFrame0,
					Rendering.CachedStartFrame1,
					Rendering.CachedEndFrame1,
					Rendering.CachedStartFrame2,
					Rendering.CachedEndFrame2,
					Rendering.CachedPlayRate0 * CachedSampleRate,
					Rendering.CachedPlayRate1 * CachedSampleRate);
			Data.AnimTracksB[NewInstanceId] =
				UE::FogOfWar::Private::EncodeAnimTracksB(
					Rendering.CachedPlayRate2 * CachedSampleRate,
					Rendering.CachedLoop0,
					Rendering.CachedLoop1,
					Rendering.CachedLoop2,
					bRegisterRememberedSnapshot
						|| Rendering.bNoFrameExtrap);
			// 骨骼管线在注册时写入初始轨道状态。
			if (Data.bBonePipelineEnabled)
			{
				Data.BoneStateArray.Write()[NewInstanceId] = UE::FogOfWar::Private::MakeBoneState(
					Rendering, Animating.PackSnapshot,
					bRegisterRememberedSnapshot ? &RegisterLastSeen->SnapshotDynamicParams0 : nullptr);
			}

			// 记录带有记忆片段的单位当前是否在显示快照。
			if (RegisterLastSeen)
			{
				RegisterLastSeen->bShowingSnapshot = bRegisterRememberedSnapshot;
			}

			Flags.SetFlag(RenderingFlag);
		}
		RegistrationQueue.Reset();
	} // End of bIsSimTick block for registration

	// Reuse the packed selection flags. No extra entity query or screen pass for an empty selection.
	if (UnitColorView)
	{
		UnitColorView->bHasSelection.store(bHasSelection.load(std::memory_order_relaxed), std::memory_order_relaxed);
	}

	// The filtered agent pass now owns its final slots. Resolve attached effects against those
	// poses before uploading the agent batches. This query excludes all agent archetypes.
	RenderNonAgents(NonAgentQuery, Context);
	for (auto RendererIt = MB.AgentRenderers.CreateIterator(); RendererIt; ++RendererIt)
	{
		// 关卡卸载的渲染器需要从兵种表中移除。
		if (!IsValid(RendererIt.Value()))
		{
			RendererIt.RemoveCurrent();
		}
	}

	int32 TotalUploadedElements = 0;
	for (const auto& [RendererId, Renderer] : MB.AgentRenderers)
	{
		int32 TextCount = 0;

		static const FName EnableTextPopName(TEXT("EnableTextPop"));
		static const FName SubTypeName(TEXT("SubType"));
		static const FName InstanceCountName(TEXT("InstanceCount"));
		static const FName LogicTickTimeName(TEXT("User.LogicTickTime"));
		static const FName LocationArrayName(TEXT("LocationArray"));
		static const FName OrientationArrayName(TEXT("OrientationArray"));
		static const FName ScaleArrayName(TEXT("ScaleArray"));
		static const FName DynamicParams0ArrayName(TEXT("DynamicParams0_Array"));
		static const FName HealthBarArrayName(TEXT("HealthBar_Opacity_CurrentRatio_TargetRatio_Array"));
		static const FName HealthBarDetailsArrayName(TEXT("HealthBarDetailsArray"));
		static const FName CustomDataArrayName(TEXT("CustomDataArray"));
		static const FName IsHiddenArrayName(TEXT("IsHidden_Array"));
		static const FName MeshIndexArrayName(TEXT("MeshIndex_Array"));
		static const FName PositionArrayName(TEXT("PositionArray"));
		static const FName StyleArrayName(TEXT("StyleArray"));
		static const FName VelocityArrayName(TEXT("VelocityArray"));
		static const FName AngVelArrayName(TEXT("AngVelArray"));
		static const FName InterpParamsArrayName(TEXT("InterpParamsArray"));
		static const FName AnimTracksAName(TEXT("AnimTracksA"));
		static const FName AnimTracksBName(TEXT("AnimTracksB"));
		static const FName UniqueIDArrayName(TEXT("UniqueIDArray"));
		static const FName RelLocArrayName(TEXT("RelLocArray"));
		static const FName RelRotArrayName(TEXT("RelRotArray"));
		static const FName RelScaleArrayName(TEXT("RelScaleArray"));
		static const FName GroupIdxArrayNames[16] = {
			FName(TEXT("GroupIdxArray_0")), FName(TEXT("GroupIdxArray_1")), FName(TEXT("GroupIdxArray_2")), FName(TEXT("GroupIdxArray_3")),
			FName(TEXT("GroupIdxArray_4")), FName(TEXT("GroupIdxArray_5")), FName(TEXT("GroupIdxArray_6")), FName(TEXT("GroupIdxArray_7")),
			FName(TEXT("GroupIdxArray_8")), FName(TEXT("GroupIdxArray_9")), FName(TEXT("GroupIdxArray_10")), FName(TEXT("GroupIdxArray_11")),
			FName(TEXT("GroupIdxArray_12")), FName(TEXT("GroupIdxArray_13")), FName(TEXT("GroupIdxArray_14")), FName(TEXT("GroupIdxArray_15"))
		};

		for (auto& BatchPair : Renderer->SpawnedRenderBatches)
		{
			auto& Data = BatchPair.Value;
			TObjectPtr<UNiagaraComponent> NiagaraSystem = Data.SpawnedNiagaraSystem;
			// 失去 Niagara 组件的批次不提交实例数据。
			if (!IsValid(NiagaraSystem)) continue;
			const int32 FrameCount = Data.LocationArray.Num();
			// Hidden holes must not inherit the previous occupant's token or bone state.
			// All occupied slots were fully written by the chunk/registration passes.
			if (FrameCount && std::memchr(Data.IsHiddenArray.GetData(), 1, FrameCount * sizeof(bool)))
			{
				for (int32 Slot = 0; Slot < FrameCount; ++Slot)
				{
					// 有可见实例的槽位保留本帧写入的动画数据。
					if (!Data.IsHiddenArray[Slot]) continue;
					Data.UniqueIDArray[Slot] = -1;
					// 隐藏的骨骼实例清除上次使用的姿势。
					if (Data.bBonePipelineEnabled) Data.BoneStateArray.Write()[Slot] = FMassBattleBoneInstanceState{};
					for (auto& Indices : Data.GroupSlotIdxArrays)
					{
						// 仅清理当前部件组实际存在的实例槽。
						if (Indices.IsValidIndex(Slot)) Indices[Slot] = 0;
					}
				}
			}
			TotalUploadedElements += FrameCount;
			NiagaraSystem->SetVariableBool(EnableTextPopName, false);
			NiagaraSystem->SetVariableInt(SubTypeName, Renderer->SubType.Index);
			NiagaraSystem->SetVariableInt(InstanceCountName, FrameCount);
			TextCount += Data.TextData.Text_Location_Array.Num();

			// Warm empty components keep their CPU allocation and Niagara system,
			// but they do not receive seven empty Array DI uploads every frame.
			if (FrameCount == 0)
			{
				continue;
			}

			// 只有模拟步完成时才推进渲染器的逻辑时间戳。
			if (bIsSimTick)
			{
				NiagaraSystem->SetVariableFloat(
					LogicTickTimeName,
					static_cast<float>(FogWorldTimeSeconds));
			}

			TRACE_CPUPROFILER_EVENT_SCOPE(FogAgentArraySubmit);
			UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayVector(NiagaraSystem, LocationArrayName, Data.LocationArray);
			UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayQuat(NiagaraSystem, OrientationArrayName, Data.OrientationArray);
			UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayVector(NiagaraSystem, ScaleArrayName, Data.ScaleArray);
			UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayVector4(NiagaraSystem, DynamicParams0ArrayName, Data.DynamicParams0_Array);
			UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayVector(NiagaraSystem, HealthBarArrayName, Data.HealthBar_Opacity_CurrentRatio_TargetRatio_Array);
			if (Data.bUseHealthBarDetailsArray) UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayVector4(NiagaraSystem, HealthBarDetailsArrayName, Data.HealthBarDetailsArray);
			if (Data.bUseCustomDataArray) UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayFloat(NiagaraSystem, CustomDataArrayName, Data.CustomDataArray);
			UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayBool(NiagaraSystem, IsHiddenArrayName, Data.IsHiddenArray);
			// 使用网格索引选择外观的批次需要上传网格列。
			if (Data.bUseMeshIndexArray) UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayInt32(NiagaraSystem, MeshIndexArrayName, Data.CurrentLODArray);
			for (int32 SlotIndex = 0; SlotIndex < Data.Combination.NumGroupSlots && SlotIndex < Data.GroupSlotIdxArrays.Num(); ++SlotIndex)
			{
				const FName SlotName = Data.GroupSlotParamNames.IsValidIndex(SlotIndex)
					? Data.GroupSlotParamNames[SlotIndex]
					: ((SlotIndex < 16) ? GroupIdxArrayNames[SlotIndex] : FName(*FString::Printf(TEXT("GroupIdxArray_%d"), SlotIndex)));
				UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayInt32(NiagaraSystem,
					SlotName, Data.GroupSlotIdxArrays[SlotIndex]);
			}

			// 位置数组模式按实例提交世界坐标。
			if (Data.bUsePositionArray) UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayPosition(NiagaraSystem, PositionArrayName, Data.LocationArray);
			// 使用样式变体的批次才上传样式列。
			if (Data.bUseStyleArray) UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayInt32(NiagaraSystem, !Data.StyleArrayParamName.IsNone() ? Data.StyleArrayParamName : StyleArrayName, Data.StyleArray);
			// 运动预测使用单位线速度。
			if (Data.bUseVelocityArray) UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayVector(NiagaraSystem, VelocityArrayName, Data.VelocityArray);
			// 旋转预测使用单位角速度。
			if (Data.bUseAngVelArray) UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayVector(NiagaraSystem, AngVelArrayName, Data.AngVelArray);
			// 由渲染端平滑的批次才需要插值参数。
			if (Data.bUseInterpParamsArray) UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayVector4(NiagaraSystem, InterpParamsArrayName, Data.InterpParamsArray);
			// 第一组动画轨道由启用它的 Niagara 资源消费。
			if (Data.bUseAnimTracksA) UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayVector4(NiagaraSystem, AnimTracksAName, Data.AnimTracksA);
			// 第二组动画轨道仅供多轨混合使用。
			if (Data.bUseAnimTracksB) UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayVector4(NiagaraSystem, AnimTracksBName, Data.AnimTracksB);
			// 需要跨帧跟踪实例的资源接收稳定编号。
			if (Data.bUseUniqueIDArray) UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayInt32(NiagaraSystem, UniqueIDArrayName, Data.UniqueIDArray);
			// 有相对位移的部件接收位置偏移。
			if (Data.bUseRelLocArray) UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayVector(NiagaraSystem, RelLocArrayName, Data.RelLocArray);
			// 有独立朝向的部件接收相对旋转。
			if (Data.bUseRelRotArray) UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayQuat(NiagaraSystem, RelRotArrayName, Data.RelRotArray);
			// 有独立尺寸的部件接收相对缩放。
			if (Data.bUseRelScaleArray) UNiagaraDataInterfaceArrayFunctionLibrary::SetNiagaraArrayVector(NiagaraSystem, RelScaleArrayName, Data.RelScaleArray);

		}

		// 只有配置了飘字通道且有新文字的兵种才发起写入。
		if (TextCount > 0 && IsValid(Renderer->NDC_TextPop) && !Renderer->SpawnedRenderBatches.IsEmpty())
		{
			FFogMassTextPopWriter Writer;
			Writer.DebugSource = TEXT("MassBattleRenderProcessor");

			// 通道接受本批数据后才消耗待显示的文字。
			if (Writer.BeginWrite(GetWorld(), Renderer->NDC_TextPop->Get(), FNiagaraDataChannelSearchParameters(), TextCount, false, true, true))
			{
				Writer.InitBuffers();
				int32 PoppedText = 0;
				for (auto& BatchPair : Renderer->SpawnedRenderBatches)
				{
					auto& Data = BatchPair.Value;
					int32 Num = Data.TextData.Text_Location_Array.Num();
					// 跳过没有文字的批次，写入偏移只累计实际文字数。
					if (Num > 0)
					{
						Writer.AppendBatch(PoppedText, Data.TextData.Text_Location_Array, Data.TextData.Text_Value_Style_Scale_Offset_Array, Data.GetTextPopRoute(RendererId, Renderer->SubType.Index));
						PoppedText += Num;
					}
				}
				Writer.EndWrite();

				// Clear text data after writing to prevent re-triggering on render-only frames
				for (auto& BatchPair : Renderer->SpawnedRenderBatches)
				{
					BatchPair.Value.TextData.Text_Location_Array.Reset();
					BatchPair.Value.TextData.Text_Value_Style_Scale_Offset_Array.Reset();
				}
			}

			Renderer->SpawnedRenderBatches.CreateIterator().Value().SpawnedNiagaraSystem->SetVariableBool(EnableTextPopName, true);
		}
	}
	CSV_CUSTOM_STAT(FogMassBattleRender, UploadedElements, TotalUploadedElements, ECsvCustomStatOp::Set);
	FogRenderSubsystem->PublishAgentRenderWorkload(
		ActiveRenderEntitiesScratch.Num(),
		TotalUploadedElements);
}



int32 UMassBattleFogAgentRenderProcessor::AddRenderBatch(AMassBattleAgentRenderer* RendererActor)
{
	// 没有粒子资源的渲染器不能创建 Niagara 批次。
	if (!IsValid(RendererActor) || !IsValid(RendererActor->NiagaraSystemAsset))
	{
		return INDEX_NONE;
	}

	const TWeakObjectPtr<AMassBattleAgentRenderer> WeakRenderer(RendererActor);
	NiagaraSpawnFailures.RemoveAllSwap([](const TWeakObjectPtr<AMassBattleAgentRenderer>& Entry) { return !Entry.IsValid(); });
	if (NiagaraSpawnFailures.Contains(WeakRenderer))
	{
		return INDEX_NONE;
	}

	UNiagaraSystem* const SystemAsset = RendererActor->NiagaraSystemAsset;
	if (!SystemAsset->IsReadyToRun())
	{
		return INDEX_NONE;
	}

	const int32 TextureHeight = static_cast<int32>(GetMax2DTextureDimension());
	const int32 RequestedSlots = RendererActor->RenderBatchSize;
	const int32 LaneLimit = MAX_int32 / FMath::Max(1, RendererActor->NumGroupSlots);
	const int32 SlotLimit = FMath::Min(TextureHeight, LaneLimit);
	if (RequestedSlots <= 0 || SlotLimit <= 0)
	{
		NiagaraSpawnFailures.Add(WeakRenderer);
		return INDEX_NONE;
	}
	if (RequestedSlots > SlotLimit)
	{
		RendererActor->RenderBatchSize = FMath::Min(TextureHeight, SlotLimit);
	}

	const int32 NewBatchId = RendererActor->NextRenderBatchId++;
	auto& RenderBatches = RendererActor->SpawnedRenderBatches;
	FAgentRenderBatchData& NewData = RenderBatches.Emplace(NewBatchId);

	const FNiagaraParameterStore& ExposedParams = SystemAsset->GetExposedParameters();
	{
		const FNiagaraVariable DetailsVar(FNiagaraTypeDefinition(UNiagaraDataInterfaceArrayFloat4::StaticClass()), FName("User.HealthBarDetailsArray"));
		NewData.bUseHealthBarDetailsArray = ExposedParams.IndexOf(DetailsVar) != INDEX_NONE;
		const FNiagaraVariable CustomVar(FNiagaraTypeDefinition(UNiagaraDataInterfaceArrayFloat::StaticClass()), FName("User.CustomDataArray"));
		NewData.bUseCustomDataArray = ExposedParams.IndexOf(CustomVar) != INDEX_NONE;
	}

	NewData.Reserve(RendererActor->RenderBatchSize);
	NewData.NextFreeSlot = 0;
	NewData.Combination.NumCombinations = FMath::Max(1, RendererActor->NumCombinations);
	NewData.Combination.NumGroupSlots = FMath::Max(0, RendererActor->NumGroupSlots);
	NewData.Combination.SlotCombinationMap = RendererActor->SlotCombinationMap;
	NewData.Combination.SlotEntryCounts = RendererActor->SlotEntryCounts;
	NewData.Combination.SlotRandomOffsets = RendererActor->SlotRandomOffsets;
	NewData.Combination.SlotRandomValues = RendererActor->SlotRandomValues;

	NewData.GroupSlotIdxArrays.SetNum(NewData.Combination.NumGroupSlots);
	NewData.GroupSlotParamNames.Reset();
	for (TArray<int32>& SlotArray : NewData.GroupSlotIdxArrays)
	{
		SlotArray.Init(0, NewData.BatchSize);
	}
	for (int32 SlotIdx = 0; SlotIdx < NewData.Combination.NumGroupSlots; ++SlotIdx)
	{
		NewData.GroupSlotParamNames.Add(FName(*FString::Printf(TEXT("GroupIdxArray_%d"), SlotIdx)));
	}
	NewData.RandomSlotCache.Init(0, NewData.BatchSize * NewData.Combination.NumGroupSlots);
	NewData.RandomSlotSubIndexKey.Init(INDEX_NONE, NewData.BatchSize);

	UNiagaraComponent* System = UNiagaraFunctionLibrary::SpawnSystemAtLocation(
		GetWorld(), SystemAsset, RendererActor->GetActorLocation(), FRotator::ZeroRotator, FVector(1), false, true, ENCPoolMethod::None, true);
	if (!System || !System->GetSystemInstanceController().IsValid())
	{
		if (IsValid(System))
		{
			System->DeactivateImmediate();
			System->DestroyComponent();
		}
		RenderBatches.Remove(NewBatchId);
		NiagaraSpawnFailures.Add(WeakRenderer);
		return INDEX_NONE;
	}

	System->SetVariableStaticMesh(TEXT("AgentMesh"), RendererActor->AgentMesh);
	System->SetCastShadow(RendererActor->bCastShadows);
	// Keep channel 0 for shadow casting. Channel 2 marks the visible unit pixels.
	if (!UnitColorView)
	{
		UnitColorView = FSceneViewExtensions::NewExtension<FMassBattleUnitColorViewExtension>(GetWorld());
	}
	System->SetLightingChannels(true, false, true);

	TArray<FNiagaraVariable> UserVars;
	System->GetOverrideParameters().GetParameters(UserVars);
	for (const FNiagaraVariable& Var : UserVars)
	{
		const FName VarName = Var.GetName();
		if (VarName == FName("User.PositionArray")) NewData.bUsePositionArray = true;
		else if (VarName == FName("User.StyleTypeArray"))
		{
			NewData.bUseStyleArray = true;
			NewData.StyleArrayParamName = FName("StyleTypeArray");
		}
		else if (VarName == FName("User.StyleArray"))
		{
			NewData.bUseStyleArray = true;
			if (NewData.StyleArrayParamName != FName("StyleTypeArray")) NewData.StyleArrayParamName = FName("StyleArray");
		}
		else if (VarName == FName("User.VelocityArray")) NewData.bUseVelocityArray = true;
		else if (VarName == FName("User.AngVelArray")) NewData.bUseAngVelArray = true;
		else if (VarName == FName("User.InterpParamsArray")) NewData.bUseInterpParamsArray = true;
		else if (VarName == FName("User.AnimTracksA")) NewData.bUseAnimTracksA = true;
		else if (VarName == FName("User.AnimTracksB")) NewData.bUseAnimTracksB = true;
		else if (VarName == FName("User.UniqueIDArray")) NewData.bUseUniqueIDArray = true;
		else if (VarName == FName("User.RelLocArray")) NewData.bUseRelLocArray = true;
		else if (VarName == FName("User.RelRotArray")) NewData.bUseRelRotArray = true;
		else if (VarName == FName("User.RelScaleArray")) NewData.bUseRelScaleArray = true;
		else if (VarName == FName("User.MeshIndex_Array")) NewData.bUseMeshIndexArray = true;
		else if (VarName == FName("User.GroupIdxArray_0")) NewData.bUseGroupSlotArrays = true;
		else if (VarName == FName("User.TextPopRoute") && Var.GetType() == FNiagaraTypeDefinition::GetIntDef()) NewData.bUseTextPopRoute = true;
	}

	NewData.bNewPredictionModel = NewData.bUseRelLocArray || NewData.bUseRelRotArray || NewData.bUseRelScaleArray;
	NewData.SpawnedNiagaraSystem = System;

	// Baked bone CS pipeline setup (mirrors UMassBattleRenderProcessor::AddRenderBatch)
	if (UMassBattleATTDataAsset* BoneDA = RendererActor->BoneAnimDataAsset)
	{
		UTexture2D* PosTex = BoneDA->GetBonePositionTexture();
		UTexture2D* RotTex = BoneDA->GetBoneRotationTexture();
		const int32 NumBones = BoneDA->NumBones;
		if (IsValid(PosTex) && IsValid(RotTex) && NumBones > 0 && NewData.BoneScale.Init(*BoneDA, RendererActor, NewData.BatchSize))
		{
			NewData.bBonePipelineEnabled = true;
			NewData.BoneNumBones = static_cast<uint32>(NumBones);
			NewData.BoneRowsPerFrame = static_cast<uint32>(FMath::Max(1, BoneDA->BoneRowsPerFrame));
			if (const FTexturePlatformData* PosPD = PosTex->GetPlatformData())
			{
				NewData.BoneBakedWidth = static_cast<uint32>(PosPD->SizeX);
				NewData.BoneBakedHeight = static_cast<uint32>(PosPD->SizeY);
			}
			else
			{
				NewData.BoneBakedWidth = static_cast<uint32>(PosTex->GetSizeX());
				NewData.BoneBakedHeight = static_cast<uint32>(PosTex->GetSizeY());
			}
			NewData.BoneGpuBatch.Init(NumBones, NewData.BatchSize);

			auto MakeBoneRT = [NumBones, Slots = NewData.BatchSize]() -> UTextureRenderTarget2D*
			{
				UTextureRenderTarget2D* RT = NewObject<UTextureRenderTarget2D>(GetTransientPackage());
				if (IsValid(RT))
				{
					RT->bSupportsUAV = true;
					RT->InitCustomFormat(NumBones, Slots, PF_A32B32G32R32F, true);
					RT->bAutoGenerateMips = false;
					RT->UpdateResourceImmediate(true);
					RT->AddToRoot();
				}
				return RT;
			};
			NewData.BonePosRT = MakeBoneRT();
			NewData.BoneRotRT = MakeBoneRT();
			NewData.BonePosRT_Prev = MakeBoneRT();
			NewData.BoneRotRT_Prev = MakeBoneRT();

			if (RendererActor->BoneBaseMaterial)
			{
				const FNiagaraVariableBase BoneMaterialParameter(
					FNiagaraTypeDefinition::GetUMaterialDef(), RendererActor->BoneMaterialVariableName);
				if (ExposedParams.IndexOf(BoneMaterialParameter) != INDEX_NONE)
				{
					NewData.BoneMaterialInstance = UMaterialInstanceDynamic::Create(RendererActor->BoneBaseMaterial, RendererActor);
					NewData.BoneMaterialInstance->SetTextureParameterValue(TEXT("MB_InstBonePosition"), NewData.BonePosRT);
					NewData.BoneMaterialInstance->SetTextureParameterValue(TEXT("MB_InstBoneRotation"), NewData.BoneRotRT);
					NewData.BoneMaterialInstance->SetTextureParameterValue(TEXT("MB_InstBonePositionPrev"), NewData.BonePosRT_Prev);
					NewData.BoneMaterialInstance->SetTextureParameterValue(TEXT("MB_InstBoneRotationPrev"), NewData.BoneRotRT_Prev);
					NewData.BoneScale.Bind(*NewData.BoneMaterialInstance);
					NewData.BoneMaterialInstance->SetScalarParameterValue(TEXT("MB_InstBoneNumBones"), static_cast<float>(NumBones));
					NewData.BoneMaterialInstance->SetScalarParameterValue(TEXT("MB_InstBoneNumSlots"), static_cast<float>(NewData.BatchSize));
					System->SetVariableMaterial(RendererActor->BoneMaterialVariableName, NewData.BoneMaterialInstance);
				}

				if (RendererActor->BoneRendererMaterials.Num() > 0)
				{
					const FName VarBase = RendererActor->BoneMaterialVariableName;
					for (const FMassBattleBoneRendererMaterials& RendererMaterials : RendererActor->BoneRendererMaterials)
					{
						if (RendererMaterials.bStaticMaterials || RendererMaterials.BoneStreamIndex != 0)
						{
							continue;
						}
						TMap<FName, UMaterialInstanceDynamic*> MIDsByParam;
						for (int32 SectionIndex = 0; SectionIndex < RendererMaterials.SectionMaterials.Num(); ++SectionIndex)
						{
							UMaterialInstanceDynamic* SectionMID = nullptr;
							if (UMaterialInterface* SectionMaterial = RendererMaterials.SectionMaterials[SectionIndex])
							{
								const FName SectionParam = RendererMaterials.SectionParams.IsValidIndex(SectionIndex)
									? RendererMaterials.SectionParams[SectionIndex]
									: FMassBattleBoneParamName::Make(VarBase, RendererMaterials.PartIndex, RendererMaterials.VersionIndex, SectionIndex);
								SectionMID = MIDsByParam.FindRef(SectionParam);
								if (!SectionMID)
								{
									SectionMID = UMaterialInstanceDynamic::Create(SectionMaterial, RendererActor);
									SectionMID->SetTextureParameterValue(TEXT("MB_InstBonePosition"), NewData.BonePosRT);
									SectionMID->SetTextureParameterValue(TEXT("MB_InstBoneRotation"), NewData.BoneRotRT);
									SectionMID->SetTextureParameterValue(TEXT("MB_InstBonePositionPrev"), NewData.BonePosRT_Prev);
									SectionMID->SetTextureParameterValue(TEXT("MB_InstBoneRotationPrev"), NewData.BoneRotRT_Prev);
									NewData.BoneScale.Bind(*SectionMID);
									SectionMID->SetScalarParameterValue(TEXT("MB_InstBoneNumBones"), static_cast<float>(NumBones));
									SectionMID->SetScalarParameterValue(TEXT("MB_InstBoneNumSlots"), static_cast<float>(NewData.BatchSize));
									System->SetVariableMaterial(SectionParam, SectionMID);
									MIDsByParam.Add(SectionParam, SectionMID);
								}
							}
							NewData.BoneSectionMIDs.Add(SectionMID);
						}
					}
				}
			}
		}
	}

	RendererActor->OnEndPlay.AddUniqueDynamic(this, &UMassBattleFogAgentRenderProcessor::ReleaseRendererBoneTargets);
	return NewBatchId;
}

// ------------------------------------------------------------------------------------------------
// NEW HELPER: Calculate Play Rate based on User Logic
// PlayRate = (TotalFrames / SampleRate) / TargetDuration
// ------------------------------------------------------------------------------------------------
static float CalculateFogPlayRate(float StartFrame, float EndFrame, float TargetDuration, int32 SampleRate)
{
	// 零时长动作直接使用目标播放速度。
	if (TargetDuration <= KINDA_SMALL_NUMBER) return 1.0f;
	float TotalFrames = FMath::Abs(EndFrame - StartFrame);
	// (Frames / SampleRate) = Natural Time in Seconds
	// Rate = NaturalTime / TargetTime
	return (TotalFrames / (float)SampleRate) / TargetDuration;
}

// Resolve a clip tuple from FAnimShared using 1.20.7's phase-slot table.
static FVector4f GetFogPhaseClip(const FAnimShared& Animation, const FAnimating& Animating, const uint8 CombinationRow, const EMassBattleAnimPhase Phase)
{
	const uint8 Slot = Animating.PhaseSlots.Get(Phase);
	return AnimationHelpers::GetClip(Animation, CombinationRow, Phase, Slot != AnimationHelpers::INVALID_ANIM_INDEX ? Slot : 0);
}

static float ResolveFogRandomStartFrame(const FVector4f& Clip, const float RandomStartPhase)
{
	const float Span = FMath::Max(0.f, Clip.W - Clip.Z);
	return Clip.Z + FMath::Clamp(RandomStartPhase, 0.f, 1.f) * Span;
}

void UMassBattleFogAgentRenderProcessor::UpdateAnimBlendLevel1(FPerLevelAnimState& State, const FAnimShared& Animation, const FAnimating& Animating, const uint8 CombinationRow, EAnimState CurrentState, bool bStateChanged, float DeltaTime, const FAppear& Appear, const FAttack& Attack, const FHit& Hit, const FDeath& Death, float AttackSpeedMultiplier, bool& bOutReset0)
{
	// 进入新动画状态时切换主轨道。
	if (bStateChanged)
	{
		State.Lerp0 = 0;
		State.Lerp1 = 0;
		bOutReset0 = true;

		FVector4f CurrentAnimData;

		switch (CurrentState)
		{
			case EAnimState::Idle:
			case EAnimState::BS_IdleMove:
				CurrentAnimData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Locomotion_Idle);
				State.Index0 = static_cast<uint8>(CurrentAnimData.X);
				State.StartFrame0 = static_cast<uint16>(CurrentAnimData.Z);
				State.EndFrame0 = static_cast<uint16>(CurrentAnimData.W);
				State.bLoop0 = true;
				State.PlayRate0 = CalculateFogPlayRate(State.StartFrame0, State.EndFrame0, CurrentAnimData.Y, Animating.SampleRate);
				{
					FVector4f MoveAnimCheck = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Locomotion_Walk);
					// 同一移动片段连续播放时保留步态进度。
					if (CurrentAnimData.X == MoveAnimCheck.X && Animating.PreviousAnimState == EAnimState::Move)
						bOutReset0 = false; // Same anim - inherit play progress
					else
						State.CurrentFrame0 = ResolveFogRandomStartFrame(CurrentAnimData, Animating.RandomStartPhase);
				}
				break;
			case EAnimState::Move:
				CurrentAnimData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Locomotion_Walk);
				State.Index0 = static_cast<uint8>(CurrentAnimData.X);
				State.StartFrame0 = static_cast<uint16>(CurrentAnimData.Z);
				State.EndFrame0 = static_cast<uint16>(CurrentAnimData.W);
				State.bLoop0 = true;
				State.PlayRate0 = CalculateFogPlayRate(State.StartFrame0, State.EndFrame0, CurrentAnimData.Y, Animating.SampleRate);
				{
					FVector4f IdleAnimCheck = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Locomotion_Idle);
					// 同一待机片段连续播放时保留当前姿势。
					if (CurrentAnimData.X == IdleAnimCheck.X && Animating.PreviousAnimState == EAnimState::Idle)
						bOutReset0 = false; // Same anim - inherit play progress
					else
						State.CurrentFrame0 = ResolveFogRandomStartFrame(CurrentAnimData, Animating.RandomStartPhase);
				}
				break;
			case EAnimState::Falling:
				CurrentAnimData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Jump_FallingLoop);
				State.Index0 = static_cast<uint8>(CurrentAnimData.X);
				State.StartFrame0 = static_cast<uint16>(CurrentAnimData.Z);
				State.EndFrame0 = static_cast<uint16>(CurrentAnimData.W);
				State.bLoop0 = true;
				State.PlayRate0 = CalculateFogPlayRate(State.StartFrame0, State.EndFrame0, CurrentAnimData.Y, Animating.SampleRate);
				State.CurrentFrame0 = State.StartFrame0;
				break;
			case EAnimState::Appearing:
				CurrentAnimData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Montage_Appear);
				State.Index0 = static_cast<uint8>(CurrentAnimData.X);
				State.StartFrame0 = static_cast<uint16>(CurrentAnimData.Z);
				State.EndFrame0 = static_cast<uint16>(CurrentAnimData.W);
				State.bLoop0 = false;
				{
					float TargetDur = (Appear.bCanPlayAnim && Appear.bAnimAsDuration) ? CurrentAnimData.Y : Appear.Duration;
					State.PlayRate0 = CalculateFogPlayRate(State.StartFrame0, State.EndFrame0, TargetDur, Animating.SampleRate);
				}
				State.CurrentFrame0 = State.StartFrame0;
				break;
			case EAnimState::BeingHit:
				CurrentAnimData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Montage_Hit);
				State.Index0 = static_cast<uint8>(CurrentAnimData.X);
				State.StartFrame0 = static_cast<uint16>(CurrentAnimData.Z);
				State.EndFrame0 = static_cast<uint16>(CurrentAnimData.W);
				State.bLoop0 = false;
				{
					float TargetDur = (Hit.bPlayAnim && Hit.bAnimAsDuration) ? CurrentAnimData.Y : Hit.AnimLength;
					State.PlayRate0 = CalculateFogPlayRate(State.StartFrame0, State.EndFrame0, TargetDur, Animating.SampleRate);
				}
				State.CurrentFrame0 = State.StartFrame0;
				break;
			case EAnimState::Attacking:
				CurrentAnimData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Montage_Attack);
				State.Index0 = static_cast<uint8>(CurrentAnimData.X);
				State.StartFrame0 = static_cast<uint16>(CurrentAnimData.Z);
				State.EndFrame0 = static_cast<uint16>(CurrentAnimData.W);
				State.bLoop0 = false;
				{
					float TargetDur = (Attack.bCanPlayAnim && Attack.bAnimAsDuration) ? CurrentAnimData.Y : Attack.DurationPerRound;
					State.PlayRate0 = CalculateFogPlayRate(State.StartFrame0, State.EndFrame0, TargetDur, Animating.SampleRate);
				}
				State.PlayRate0 *= AttackSpeedMultiplier;
				State.CurrentFrame0 = State.StartFrame0;
				break;
			case EAnimState::Dying:
				CurrentAnimData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Montage_Death);
				State.Index0 = static_cast<uint8>(CurrentAnimData.X);
				State.StartFrame0 = static_cast<uint16>(CurrentAnimData.Z);
				State.EndFrame0 = static_cast<uint16>(CurrentAnimData.W);
				State.bLoop0 = false;
				{
					float TargetDur = (Death.bCanPlayAnim && Death.bAnimAsDuration) ? CurrentAnimData.Y : Death.AnimLength;
					State.PlayRate0 = CalculateFogPlayRate(State.StartFrame0, State.EndFrame0, TargetDur, Animating.SampleRate);
				}
				State.CurrentFrame0 = State.StartFrame0;
				break;
			default: break;
		}
	}
}

void UMassBattleFogAgentRenderProcessor::UpdateAnimBlendLevel2(FPerLevelAnimState& State, const FAnimShared& Animation, const FAnimating& Animating, const uint8 CombinationRow, EAnimState CurrentState, bool bStateChanged, bool bIsFirstUpdate, float DeltaTime, const FMoving& Moving, const FAppear& Appear, const FAttack& Attack, const FHit& Hit, const FDeath& Death, float AttackSpeedMultiplier, bool& bOutReset1, bool& bOutReset2)
{
	FVector4f IdleData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Locomotion_Idle);
	State.Index0 = static_cast<uint8>(IdleData.X);
	State.StartFrame0 = static_cast<uint16>(IdleData.Z);
	State.EndFrame0 = static_cast<uint16>(IdleData.W);
	State.bLoop0 = true;
	State.PlayRate0 = CalculateFogPlayRate(State.StartFrame0, State.EndFrame0, IdleData.Y, Animating.SampleRate);

	FVector4f MoveData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Locomotion_Walk);
	int32 TargetIndex1 = static_cast<int32>(MoveData.X);
	float TargetStartFrame1 = ResolveFogRandomStartFrame(MoveData, Animating.RandomStartPhase);
	float TargetEndFrame1 = MoveData.W;
	float TargetRealStartFrame1 = MoveData.Z;
	float TargetPlayRate1 = CalculateFogPlayRate(TargetRealStartFrame1, TargetEndFrame1, MoveData.Y, Animating.SampleRate);

	bool TargetLoop1 = true;
	bool bIsMontage = false;

	FVector4f MontageData;

	switch (CurrentState)
	{
		case EAnimState::Falling:
			bIsMontage = true;
			MontageData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Jump_FallingLoop);
			TargetIndex1 = static_cast<int32>(MontageData.X);
			TargetLoop1 = true;
			TargetStartFrame1 = MontageData.Z;
			TargetRealStartFrame1 = MontageData.Z;
			TargetEndFrame1 = MontageData.W;
			TargetPlayRate1 = CalculateFogPlayRate(TargetRealStartFrame1, TargetEndFrame1, MontageData.Y, Animating.SampleRate);
			break;
		case EAnimState::Appearing:
			bIsMontage = true;
			MontageData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Montage_Appear);
			TargetIndex1 = static_cast<int32>(MontageData.X);
			TargetLoop1 = false;
			TargetStartFrame1 = MontageData.Z;
			TargetRealStartFrame1 = MontageData.Z;
			TargetEndFrame1 = MontageData.W;
			{
				float TargetDur = (Appear.bCanPlayAnim && Appear.bAnimAsDuration) ? MontageData.Y : Appear.Duration;
				TargetPlayRate1 = CalculateFogPlayRate(TargetRealStartFrame1, TargetEndFrame1, TargetDur, Animating.SampleRate);
			}
			break;
		case EAnimState::BeingHit:
			bIsMontage = true;
			MontageData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Montage_Hit);
			TargetIndex1 = static_cast<int32>(MontageData.X);
			TargetLoop1 = false;
			TargetStartFrame1 = MontageData.Z;
			TargetRealStartFrame1 = MontageData.Z;
			TargetEndFrame1 = MontageData.W;
			{
				float TargetDur = (Hit.bPlayAnim && Hit.bAnimAsDuration) ? MontageData.Y : Hit.AnimLength;
				TargetPlayRate1 = CalculateFogPlayRate(TargetRealStartFrame1, TargetEndFrame1, TargetDur, Animating.SampleRate);
			}
			break;
		case EAnimState::Attacking:
			bIsMontage = true;
			MontageData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Montage_Attack);
			TargetIndex1 = static_cast<int32>(MontageData.X);
			TargetLoop1 = false;
			TargetStartFrame1 = MontageData.Z;
			TargetRealStartFrame1 = MontageData.Z;
			TargetEndFrame1 = MontageData.W;
			{
				float TargetDur = (Attack.bCanPlayAnim && Attack.bAnimAsDuration) ? MontageData.Y : Attack.DurationPerRound;
				TargetPlayRate1 = CalculateFogPlayRate(TargetRealStartFrame1, TargetEndFrame1, TargetDur, Animating.SampleRate);
				TargetPlayRate1 *= AttackSpeedMultiplier;
			}
			break;
		case EAnimState::Dying:
			bIsMontage = true;
			MontageData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Montage_Death);
			TargetIndex1 = static_cast<int32>(MontageData.X);
			TargetLoop1 = false;
			TargetStartFrame1 = MontageData.Z;
			TargetRealStartFrame1 = MontageData.Z;
			TargetEndFrame1 = MontageData.W;
			{
				float TargetDur = (Death.bCanPlayAnim && Death.bAnimAsDuration) ? MontageData.Y : Death.AnimLength;
				TargetPlayRate1 = CalculateFogPlayRate(TargetRealStartFrame1, TargetEndFrame1, TargetDur, Animating.SampleRate);
			}
			break;
		default: break;
	}

	// 首帧直接建立两轨的初始权重和帧号。
	if (bIsFirstUpdate)
	{
		State.Index1 = static_cast<uint8>(TargetIndex1);
		State.PlayRate1 = TargetPlayRate1;
		State.CurrentFrame1 = TargetStartFrame1;
		State.StartFrame1 = static_cast<uint16>(TargetRealStartFrame1);
		State.EndFrame1 = static_cast<uint16>(TargetEndFrame1);
		State.bLoop1 = TargetLoop1;
	}

	bool bSlot1MatchesTarget = (State.Index1 == TargetIndex1);

	// 已经使用目标片段的轨道可以原地调整播放参数。
	if (bSlot1MatchesTarget)
	{
		// 新的独立动作即使复用同一片段也从起点重播。
		if (bStateChanged && bIsMontage)
		{
			State.CurrentFrame1 = TargetStartFrame1;
			State.PlayRate1 = TargetPlayRate1;
			State.StartFrame1 = static_cast<uint16>(TargetRealStartFrame1);
			State.EndFrame1 = static_cast<uint16>(TargetEndFrame1);
			State.bLoop1 = TargetLoop1;
			bOutReset1 = true;
		}
		float TargetLerp = 0.f;
		// 独立动作使用动作混合权重。
		if (bIsMontage)
		{
			TargetLerp = 1.0f;
			State.Lerp0 = bIsFirstUpdate ? AnimationHelpers::FloatToNormalizedUint8(TargetLerp) : AnimationHelpers::FloatToNormalizedUint8(FMath::FInterpTo(AnimationHelpers::NormalizedUint8ToFloat(State.Lerp0), TargetLerp, DeltaTime, Animation.AnimBlendSpeed));
		}
		else
		{
			float EffectiveVelocity = Moving.CurrentVelocity.Size2D();
			{
				const TRange<float> InputRange(Animation.BS_IdleMove[0], Animation.BS_IdleMove[1]);
				const TRange<float> OutputRange(0.f, 1.f);
				TargetLerp = FMath::GetMappedRangeValueClamped(InputRange, OutputRange, EffectiveVelocity);
			}
			State.Lerp0 = bIsFirstUpdate ? AnimationHelpers::FloatToNormalizedUint8(TargetLerp) : AnimationHelpers::FloatToNormalizedUint8(FMath::FInterpTo(AnimationHelpers::NormalizedUint8ToFloat(State.Lerp0), TargetLerp, DeltaTime, Animation.AnimBlendSpeed));
			// 待机和移动共用同一资源时用速度驱动播放倍率。
			if (IdleData.X == MoveData.X)
			{
				// Same anim: use smoothed alpha as playrate multiplier (0 = stopped, 1 = full rate)
				float Alpha = AnimationHelpers::NormalizedUint8ToFloat(State.Lerp0);
				State.PlayRate0 = TargetPlayRate1 * Alpha;
				State.PlayRate1 = TargetPlayRate1 * Alpha;
				State.CurrentFrame0 = State.CurrentFrame1;
			}
		}
	}
	else
	{
		State.Lerp0 = AnimationHelpers::FloatToNormalizedUint8(FMath::FInterpTo(AnimationHelpers::NormalizedUint8ToFloat(State.Lerp0), 0.0f, DeltaTime, Animation.AnimBlendSpeed * 2.0f));
		// 切换独立动作时先在第三轨准备目标片段。
		if (bIsMontage)
		{
			// 仅在候选动作变化时重新设置第三轨起点。
			if (State.Index2 != TargetIndex1)
			{
				State.Index2 = static_cast<uint8>(TargetIndex1);
				State.PlayRate2 = TargetPlayRate1;
				State.CurrentFrame2 = TargetStartFrame1;
				State.StartFrame2 = static_cast<uint16>(TargetRealStartFrame1);
				State.EndFrame2 = static_cast<uint16>(TargetEndFrame1);
				State.bLoop2 = TargetLoop1;
				bOutReset2 = true;
			}
		}
		// 旧轨权重降至约百分之五后允许换片。
		if (State.Lerp0 < 13) // 0.05 * 255 ≈ 13
		{
			// 独立动作换片时将准备好的第三轨转入第二轨。
			if (bIsMontage)
			{
				State.Index1 = static_cast<uint8>(State.Index2);
				State.PlayRate1 = State.PlayRate2;
				State.CurrentFrame1 = State.CurrentFrame2;
				State.StartFrame1 = static_cast<uint16>(State.StartFrame2);
				State.EndFrame1 = static_cast<uint16>(State.EndFrame2);
				State.bLoop1 = State.bLoop2;
				State.Index2 = AnimationHelpers::INVALID_ANIM_INDEX;
			}
			else
			{
				State.Index1 = static_cast<uint8>(TargetIndex1);
				State.PlayRate1 = TargetPlayRate1;
				State.CurrentFrame1 = TargetStartFrame1;
				State.StartFrame1 = static_cast<uint16>(TargetRealStartFrame1);
				State.EndFrame1 = static_cast<uint16>(TargetEndFrame1);
				State.bLoop1 = TargetLoop1;
				bOutReset1 = true;
			}
		}
	}
	State.Lerp1 = 0;
}

void UMassBattleFogAgentRenderProcessor::UpdateAnimBlendLevel3(FPerLevelAnimState& State, const FAnimShared& Animation, const FAnimating& Animating, const uint8 CombinationRow, EAnimState CurrentState, bool bStateChanged, bool bIsFirstUpdate, float DeltaTime, const FMoving& Moving, const FAppear& Appear, const FAttack& Attack, const FHit& Hit, const FDeath& Death, float AttackSpeedMultiplier, bool& bOutReset0, bool& bOutReset1, bool& bOutReset2)
{
	float TargetLerp0 = 0.f;

	FVector4f IdleData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Locomotion_Idle);
	FVector4f MoveData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Locomotion_Walk);

	// 指定独立动作时使用所选动画资源。
	if (CurrentState == EAnimState::Montage)
	{
		const EMassBattleAnimPhase MontagePhase = static_cast<EMassBattleAnimPhase>(Animating.MontagePhase);
		const FVector4f MontageData = GetFogPhaseClip(Animation, Animating, CombinationRow, MontagePhase);
		if (MontageData.X >= 0.f)
		{
			State.Index2 = static_cast<uint8>(MontageData.X);
			State.bLoop2 = Animating.bMontageLooping;
			State.StartFrame2 = static_cast<uint16>(MontageData.Z);
			State.EndFrame2 = static_cast<uint16>(MontageData.W);
			State.CurrentFrame2 = State.StartFrame2;
			State.PlayRate2 = Animating.MontagePlayRate;
			bOutReset2 = true;
		}
	}

	bool bUseSingleAnimScaling = (IdleData.X == MoveData.X);
	float EffectiveVelocity = Moving.CurrentVelocity.Size2D();
	{
		const TRange<float> InputRange(Animation.BS_IdleMove[0], Animation.BS_IdleMove[1]);
		const TRange<float> OutputRange(0.f, 1.f);
		TargetLerp0 = FMath::GetMappedRangeValueClamped(InputRange, OutputRange, EffectiveVelocity);
	}

	bool bIsMontageState = (CurrentState != EAnimState::BS_IdleMove);

	// 只有状态切换才重建三轨混合关系。
	if (bStateChanged)
	{
		// 进入独立动作时保留旧动作作为过渡基础。
		if (bIsMontageState)
		{
			bOutReset2 = true;
			FVector4f MontageData;

			switch (CurrentState)
			{
				case EAnimState::Falling:
					MontageData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Jump_FallingLoop);
					State.Index2 = static_cast<uint8>(MontageData.X);
					State.bLoop2 = true;
					State.StartFrame2 = static_cast<uint16>(MontageData.Z);
					State.EndFrame2 = static_cast<uint16>(MontageData.W);
					State.CurrentFrame2 = State.StartFrame2;
					State.PlayRate2 = CalculateFogPlayRate(State.StartFrame2, State.EndFrame2, MontageData.Y, Animating.SampleRate);
					break;
				case EAnimState::Appearing:
					MontageData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Montage_Appear);
					State.Index2 = static_cast<uint8>(MontageData.X);
					State.bLoop2 = false;
					State.StartFrame2 = static_cast<uint16>(MontageData.Z);
					State.EndFrame2 = static_cast<uint16>(MontageData.W);
					State.CurrentFrame2 = State.StartFrame2;
					{
						float TargetDur = (Appear.bCanPlayAnim && Appear.bAnimAsDuration) ? MontageData.Y : Appear.Duration;
						State.PlayRate2 = CalculateFogPlayRate(State.StartFrame2, State.EndFrame2, TargetDur, Animating.SampleRate);
					}
					break;
				case EAnimState::BeingHit:
					MontageData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Montage_Hit);
					State.Index2 = static_cast<uint8>(MontageData.X);
					State.bLoop2 = false;
					State.StartFrame2 = static_cast<uint16>(MontageData.Z);
					State.EndFrame2 = static_cast<uint16>(MontageData.W);
					State.CurrentFrame2 = State.StartFrame2;
					{
						float TargetDur = (Hit.bPlayAnim && Hit.bAnimAsDuration) ? MontageData.Y : Hit.AnimLength;
						State.PlayRate2 = CalculateFogPlayRate(State.StartFrame2, State.EndFrame2, TargetDur, Animating.SampleRate);
					}
					break;
				case EAnimState::Attacking:
					MontageData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Montage_Attack);
					State.Index2 = static_cast<uint8>(MontageData.X);
					State.bLoop2 = false;
					State.StartFrame2 = static_cast<uint16>(MontageData.Z);
					State.EndFrame2 = static_cast<uint16>(MontageData.W);
					State.CurrentFrame2 = State.StartFrame2;
					{
						float TargetDur = (Attack.bCanPlayAnim && Attack.bAnimAsDuration) ? MontageData.Y : Attack.DurationPerRound;
						State.PlayRate2 = CalculateFogPlayRate(State.StartFrame2, State.EndFrame2, TargetDur, Animating.SampleRate);
						State.PlayRate2 = State.PlayRate2 * AttackSpeedMultiplier;
					}
					break;
				case EAnimState::Dying:
					MontageData = GetFogPhaseClip(Animation, Animating, CombinationRow, EMassBattleAnimPhase::Montage_Death);
					State.Index2 = static_cast<uint8>(MontageData.X);
					State.bLoop2 = false;
					State.StartFrame2 = static_cast<uint16>(MontageData.Z);
					State.EndFrame2 = static_cast<uint16>(MontageData.W);
					State.CurrentFrame2 = State.StartFrame2;
					{
						float TargetDur = (Death.bCanPlayAnim && Death.bAnimAsDuration) ? MontageData.Y : Death.AnimLength;
						State.PlayRate2 = CalculateFogPlayRate(State.StartFrame2, State.EndFrame2, TargetDur, Animating.SampleRate);
					}
					break;
				default: break;
			}
			State.Lerp1 = 0;
		}
	}

	// 第一轨切回待机片段时重置该片段的进度。
	if (State.Index0 != IdleData.X)
	{
		State.Index0 = static_cast<uint8>(IdleData.X);
		State.StartFrame0 = static_cast<uint16>(IdleData.Z);
		State.EndFrame0 = static_cast<uint16>(IdleData.W);
		State.CurrentFrame0 = ResolveFogRandomStartFrame(IdleData, Animating.RandomStartPhase);
		bOutReset0 = true;
	}
	State.bLoop0 = true;
	State.PlayRate0 = CalculateFogPlayRate(State.StartFrame0, State.EndFrame0, IdleData.Y, Animating.SampleRate);

	// 移动片段变化时重置第二轨播放进度。
	if (State.Index1 != MoveData.X)
	{
		State.Index1 = static_cast<uint8>(MoveData.X);
		State.StartFrame1 = static_cast<uint16>(MoveData.Z);
		State.EndFrame1 = static_cast<uint16>(MoveData.W);
		State.CurrentFrame1 = ResolveFogRandomStartFrame(MoveData, Animating.RandomStartPhase);
		bOutReset1 = true;
	}
	State.bLoop1 = true;
	State.PlayRate1 = CalculateFogPlayRate(State.StartFrame1, State.EndFrame1, MoveData.Y, Animating.SampleRate);
	// 单一片段同时表示待机与移动时按速度调整倍率。
	if (bUseSingleAnimScaling) { State.PlayRate0 = State.PlayRate1; }

	// 三轨首次显示直接采用目标权重。
	if (bIsFirstUpdate)
	{
		State.Lerp0 = AnimationHelpers::FloatToNormalizedUint8(TargetLerp0);
		State.Lerp1 = bIsMontageState ? 255 : 0;
	}
	else
	{
		State.Lerp0 = AnimationHelpers::FloatToNormalizedUint8(FMath::FInterpTo(AnimationHelpers::NormalizedUint8ToFloat(State.Lerp0), TargetLerp0, DeltaTime, Animation.AnimBlendSpeed));
		State.Lerp1 = AnimationHelpers::FloatToNormalizedUint8(FMath::FInterpTo(AnimationHelpers::NormalizedUint8ToFloat(State.Lerp1), bIsMontageState ? 1.0f : 0.0f, DeltaTime, Animation.AnimBlendSpeed * 2.0f));
	}

	// Same anim: use smoothed alpha as playrate multiplier (0 = stopped, 1 = full rate)
	if (bUseSingleAnimScaling)
	{
		float Alpha = AnimationHelpers::NormalizedUint8ToFloat(State.Lerp0);
		float BaseRate = State.PlayRate1;
		State.PlayRate0 = BaseRate * Alpha;
		State.PlayRate1 = BaseRate * Alpha;
		State.CurrentFrame0 = State.CurrentFrame1;
	}
}

void UMassBattleFogAgentRenderProcessor::AdvanceFrame(FPerLevelAnimState& State, int32 SlotIndex, float DeltaTime, int32 SampleRate, bool bSkipAdvance)
{
	// 重置动画的当帧维持指定起始姿势。
	if (bSkipAdvance) return;
	float* CurrentFramePtr;
	float* PlayRatePtr;
	uint8* IndexPtr;
	bool* LoopPtr;
	uint16* StartFramePtr;
	uint16* EndFramePtr;

	// 第一轨使用基础姿态的帧号和循环信息。
	if (SlotIndex == 0)
	{
		CurrentFramePtr = &State.CurrentFrame0; PlayRatePtr = &State.PlayRate0; IndexPtr = &State.Index0; LoopPtr = &State.bLoop0;
		StartFramePtr = &State.StartFrame0; EndFramePtr = &State.EndFrame0;
	}
	// 第二轨使用混合姿态的播放参数。
	else if (SlotIndex == 1)
	{
		CurrentFramePtr = &State.CurrentFrame1; PlayRatePtr = &State.PlayRate1; IndexPtr = &State.Index1; LoopPtr = &State.bLoop1;
		StartFramePtr = &State.StartFrame1; EndFramePtr = &State.EndFrame1;
	}
	else
	{
		CurrentFramePtr = &State.CurrentFrame2; PlayRatePtr = &State.PlayRate2; IndexPtr = &State.Index2; LoopPtr = &State.bLoop2;
		StartFramePtr = &State.StartFrame2; EndFramePtr = &State.EndFrame2;
	}

	uint8 Index = *IndexPtr;
	// 空轨道不参与播放推进。
	if (Index == AnimationHelpers::INVALID_ANIM_INDEX) return;

	float currentFrame = static_cast<float>(*CurrentFramePtr);
	float playRate = static_cast<float>(*PlayRatePtr);
	float startFrame = static_cast<float>(*StartFramePtr);
	float endFrame = static_cast<float>(*EndFramePtr);

	// Perform frame advancement
	currentFrame += DeltaTime * playRate * SampleRate;

	// 循环动作越过结尾时回到片段起始区间。
	if (*LoopPtr)
	{
		const float duration = endFrame - startFrame;
		// 有实际长度的循环片段才计算相对帧位置。
		if (duration > 0.f)
		{
			float relativeFrame = FMath::Fmod(currentFrame - startFrame, duration);
			// 倒放越过起点时从片段尾部继续。
			if (relativeFrame < 0.f) relativeFrame += duration;
			currentFrame = startFrame + relativeFrame;
		}
	}
	else
	{
		currentFrame = FMath::Clamp(currentFrame, startFrame, endFrame);
	}

	// Write back (clamped to valid frame range)
	*CurrentFramePtr = FMath::Clamp(currentFrame, 0.0f, 65535.0f);
}


