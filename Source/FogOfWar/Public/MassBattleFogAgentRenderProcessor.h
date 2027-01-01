/*
* MassBattle renderer replacement owned by FogOfWar.
* Winyunq commercial integration: see COMMERCIAL_FEATURE_LICENSE.md.
*
* Upstream source snapshot:
*   MassBattle/Private/Processors/MassBattleAgentRenderProcessor.cpp
*   SHA-256 E6250964FCF0E271BF8786D18AA9944C3146AE9761B8C87B055DFC1A8CFC1278
*   MassBattle/Public/Processors/MassBattleAgentRenderProcessor.h
*   SHA-256 1CA98E53574062A0FEB1F52EBFBC80AAE69C11F0411E85425BDBD0FFB5ECA92F
*
* Keep this snapshot mechanically synchronized when MassBattleFrame updates.
* Fog-specific edits are marked FOG-OF-WAR INSERTION below.
*/

#pragma once

#include "CoreMinimal.h"
#include "Processors/MassBattleRenderProcessor.h"
#include "Rendering/MassBattleAgentRenderer.h"
#include "Rendering/MassBattleAgentRendererKey.h"
#include "MassAPIEnums.h"
#include "MassBattleEnums.h"
#include "MassBattleStructs.h"
#include "MassEntityCollection.h"
#include "Fragments/Animation.h"
#include "Mass/EntityHandle.h"
#include "MassEntityQuery.h"
#include "Subsystems/MassBattleFogRenderSubsystem.h"
#include "NiagaraComponent.h"
#include "MassBattleFogAgentRenderProcessor.generated.h"

// Forward Declarations
struct FMoving;
struct FAppear;
struct FAttack;
struct FHit;
struct FDeath;
struct FAnimShared;
struct FAnimating;
struct FAgentRenderBatchData;
struct FStyleType;
struct FVisualize;
struct FVisualizing;
struct FStreamableHandle;
class AMassBattleAgentRenderer;
class UMassAPISubsystem;
class UMassBattleAgentSubsystem;
class UMassBattleSubsystem;
class UMassBattleHashGridSubsystem;

// Stable, lightweight identity owned by FogOfWar. Membership changes move only ProxyId integers.
struct FMassBattleFogRenderProxy
{
	FMassEntityHandle Entity;
	/** Session-stable renderer id from UMassBattleSubsystem::GetOrCreateAgentRendererId. */
	int32 RendererId = INDEX_NONE;
	int32 SubTypeIndex = INDEX_NONE;
	FSoftObjectPath RendererClass;
	int32 ActiveListIndex = INDEX_NONE;
	// Canonical particle slot. Registration may temporarily use a different free slot.
	int32 DenseBatchId = INDEX_NONE;
	int32 DenseInstanceId = INDEX_NONE;
	uint64 LastVisibleEpoch = 0;
	/** Final state produced by the camera + fog broad phase for this refresh. */
	uint8 FogVisibilityState = 0;
	bool bFriendlyTeam = false;
	bool bSnapOnNextUpdate = true;
	TArray<int32> RandomSlotCache;
	int32 RandomSlotSubIndexKey = INDEX_NONE;
	/** Set only by a 3 Hz convergence pass; removal happens on a later pass. */
	double PendingRemovalStartSimTime = -1.0;
};

struct FMassBattleFogRendererWorkSet
{
	FSoftObjectPath RendererClass;
	int32 DisplaySubTypeIndex = INDEX_NONE;

	/** Stable work-set membership. Swap removal moves one int32 only. */
	TArray<int32> ActiveProxyIds;

	// 只在本次重排期间持有 Mass 片段地址。重排结束后仅保留已分配的数量。
	struct FDenseEntry
	{
		int32 ProxyId;
		FVisualizing* Rendering;
	};
	TArray<FDenseEntry> DenseEntries;
	int32 DenseCount = 0;
	TArray<int32> FrameBatchIds;

	uint32 MembershipVersion = 0;
	uint32 DenseLayoutMembershipVersion = MAX_uint32;
	int32 DenseBatchSize = 0;
	bool bLayoutDirty = true;
	TWeakObjectPtr<AMassBattleAgentRenderer> DenseLayoutRenderer;
};

// A unified processor that handles LOD selection, Animation state updates, and Rendering data packing.
// Merges functionality from MassBattleAgentLODProcessor,
// MassBattleAgentAnimationProcessor, and MassBattleAgentRenderProcessor.
UCLASS(Config = Mass)
class FOGOFWAR_API UMassBattleFogAgentRenderProcessor : public UMassBattleRenderProcessor
{
	GENERATED_BODY()

public:

	UMassBattleFogAgentRenderProcessor();

protected:

	virtual void ConfigureQueries(const TSharedRef<FMassEntityManager>& EntityManager) override;
	virtual void Execute(FMassEntityManager& EntityManager, FMassExecutionContext& Context) override;

private:

	TSharedPtr<class FMassBattleUnitColorViewExtension, ESPMode::ThreadSafe> UnitColorView;

	/** The main entity query for this processor. */
	FMassEntityQuery EntityQuery;
	FMassEntityQuery NonAgentQuery;

	/** Low-frequency all-world minimap snapshot; never enters the heavy agent render path. */
	FMassEntityQuery MapSnapshotQuery;

	// Render admission is independent of the vision sampling cadence.
	FMassEntityQuery VisibilityWorkSetQuery;

	struct FMapWorker
	{
		TArray<FVector4f> VisionSources;
		TArray<FVector4f> FriendlyMarkers;
		TArray<FVector4f> OtherMarkers;
		TArray<FVector4f> FogVisible;
		TArray<FVector4f> SceneSamples;
	};

	struct FRegistration
	{
		FMassEntityHandle Entity;
		int32 UniqueID;
	};
	FParallelGatherer<FRegistration> RegistrationQueue;
	// 同类收集器共用一个 TLS 缓存。一个工作线程只申请一个槽，按类别存放结果。
	FParallelGatherer<FMapWorker> MapWorkers;
	FParallelGatherer<FMassBattleFogAttackRevealObservation> AttackRevealQueue;
	// Presentation-only phase. It is sampled once before the parallel minimap scan
	// and flipped only after a new snapshot has been published on the game thread.
	bool bMinimapCombatFlashWhite = true;
	// FOG-OF-WAR INSERTION: stable proxy pool + lightweight active lists.
	TArray<FMassBattleFogRenderProxy> ProxyPool;
	TArray<int32> FreeProxyIds;
	TArray<int32> ProxyIdByEntityIndex;
	TMap<int32, FMassBattleFogRendererWorkSet> RenderWorkSets;
	/** One handle per renderer class; prevents repeated requests and GT sync loads. */
	TMap<FSoftObjectPath, TSharedPtr<FStreamableHandle>> RendererClassLoadHandles;
	TArray<TWeakObjectPtr<AMassBattleAgentRenderer>> NiagaraSpawnFailures;
	TArray<FMassEntityHandle> ActiveRenderEntitiesScratch;
	// UE's version-aware collection cache. Handles are replaced only when the
	// Active membership changes; internal archetype ranges rebuild themselves
	// only when Mass reports an entity-order version change.
	TSharedPtr<UE::Mass::FEntityCollection> ActiveRenderEntityCollection;
	uint64 ActiveWorkSetMembershipVersion = 1;
	uint64 CachedActiveCollectionMembershipVersion = 0;
	uint64 VisibilityEpoch = 0;
	uint32 LastRenderWorkSetRevision = 0;
	int32 LastConvergenceTick = INDEX_NONE;
	bool bRenderWorkSetInitialized = false;
	// Workers publish representation transitions; only the game thread edits work sets.
	FParallelGatherer<int32> ChangedRepresentationRenderers;

	/** Vertical extent of the 2D fog/camera HashGrid gather. */
	UPROPERTY(Config, EditAnywhere, Category = "FogOfWar|Performance", meta = (ClampMin = "300.0", Units = "cm"))
	float ActiveWorkSetHalfHeightUU = 4096.0f;



	// Cached flag enum values for fast HasFlag/SetFlag/ClearFlag | 缓存旗标枚举值
	EEntityFlags AttackingFlag  = static_cast<EEntityFlags>(EBattleFlags::Attacking);
	EEntityFlags DeathAnimFlag  = static_cast<EEntityFlags>(EBattleFlags::DeathAnim);
	EEntityFlags AppearAnimFlag = static_cast<EEntityFlags>(EBattleFlags::AppearAnim);
	EEntityFlags AttackAnimFlag = static_cast<EEntityFlags>(EBattleFlags::AttackAnim);
	EEntityFlags HitAnimFlag    = static_cast<EEntityFlags>(EBattleFlags::HitAnim);
	EEntityFlags ActivatedFlag = static_cast<EEntityFlags>(EBattleFlags::Activated);
	EEntityFlags NotRenderingFlag = static_cast<EEntityFlags>(EBattleFlags::NotRendering);
	EEntityFlags RenderingFlag = static_cast<EEntityFlags>(EBattleFlags::Rendering);
	EEntityFlags RenderingWithParticleFlag = static_cast<EEntityFlags>(EBattleFlags::RenderingWithParticle);
	EEntityFlags RenderingWithActorFlag = static_cast<EEntityFlags>(EBattleFlags::RenderingWithActor);
	EEntityFlags DyingFlag = static_cast<EEntityFlags>(EBattleFlags::Dying);
	EEntityFlags AppearingFlag = static_cast<EEntityFlags>(EBattleFlags::Appearing);
	EEntityFlags BeingHitFlag = static_cast<EEntityFlags>(EBattleFlags::BeingHit);
	EEntityFlags PauseAnimChangeFlag = static_cast<EEntityFlags>(EBattleFlags::PauseAnimChange);
	EEntityFlags FallingFlag = static_cast<EEntityFlags>(EBattleFlags::Falling);
	EEntityFlags SlowingFlag = static_cast<EEntityFlags>(EBattleFlags::Slowing);
	EEntityFlags BeingSelectFlag = static_cast<EEntityFlags>(EBattleFlags::BeingSelect);
	EEntityFlags SelectedFlag = static_cast<EEntityFlags>(EBattleFlags::Selected);

	//----------------------------------------------------------------------------------
	// Render / Batch Management Helpers
	//----------------------------------------------------------------------------------

	int32 FindOrCreateProxy(const FMassEntityHandle Entity, int32 RendererId, int32 SubTypeIndex, const FSoftObjectPath& RendererClass);
	void ActivateProxy(int32 ProxyId);
	void DeactivateProxy(int32 ProxyId);
	void ReleaseProxy(int32 ProxyId);
	void QueueRendererClassLoad(const TSoftClassPtr<AMassBattleAgentRenderer>& RendererClass);
	void RefreshActiveRenderWorkSet(FMassExecutionContext& ProcessingContext, UMassAPISubsystem& MassAPI, UMassBattleSubsystem& MassBattle, UMassBattleAgentSubsystem& AgentSubsystem, UMassBattleFogRenderSubsystem& FogRenderSubsystem, const bool bAllowRemoval, const double SimulationTime);
	void PrepareDenseRenderFrame(
		UMassAPISubsystem& MassAPI,
		UMassBattleSubsystem& MassBattle,
		TArray<FMassEntityHandle>* OutActiveRenderEntities);
	static void SetBatchFrameCount(FAgentRenderBatchData& Data, int32 Count);
	void WriteFogGroupSlotIndices(FAgentRenderBatchData& Data, const FVisualizing& Rendering, int32 InstanceId,
		FMassBattleFogRenderProxy& Proxy, const FStyleType& StyleType, int32 AgentUniqueID);



	/** Adds a new render batch (e.g., a new Niagara system) to a renderer actor when existing ones are full. */
	int32 AddRenderBatch(AMassBattleAgentRenderer* RendererActor);

	//----------------------------------------------------------------------------------
	// Animation Logic Helpers
	//----------------------------------------------------------------------------------

	void UpdateAnimBlendLevel1(FPerLevelAnimState& State, const FAnimShared& Animation, const FAnimating& Animating, uint8 CombinationRow, EAnimState CurrentState, bool bStateChanged, float DeltaTime, const FAppear& Appear, const FAttack& Attack, const FHit& Hit, const FDeath& Death, float AttackSpeedMultiplier, bool& bOutReset0);

	void UpdateAnimBlendLevel2(FPerLevelAnimState& State, const FAnimShared& Animation, const FAnimating& Animating, uint8 CombinationRow, EAnimState CurrentState, bool bStateChanged, bool bIsFirstUpdate, float DeltaTime, const FMoving& Moving, const FAppear& Appear, const FAttack& Attack, const FHit& Hit, const FDeath& Death, float AttackSpeedMultiplier, bool& bOutReset1, bool& bOutReset2);

	void UpdateAnimBlendLevel3(FPerLevelAnimState& State, const FAnimShared& Animation, const FAnimating& Animating, uint8 CombinationRow, EAnimState CurrentState, bool bStateChanged, bool bIsFirstUpdate, float DeltaTime, const FMoving& Moving, const FAppear& Appear, const FAttack& Attack, const FHit& Hit, const FDeath& Death, float AttackSpeedMultiplier, bool& bOutReset0, bool& bOutReset1, bool& bOutReset2);

	void AdvanceFrame(FPerLevelAnimState& State, int32 SlotIndex, float DeltaTime, int32 SampleRate, bool bSkipAdvance);

	//----------------------------------------------------------------------------------
	// Inline Helpers (Animation Calculation)
	//----------------------------------------------------------------------------------

	FORCEINLINE static void ShiftSlotsForState(FPerLevelAnimState& State, int32 FromSlot, int32 ToSlot)
	{
		// Helpers to get references based on slot index
		auto GetFrame = [&](int32 Slot) -> float& { return (Slot == 2) ? State.CurrentFrame2 : ((Slot == 1) ? State.CurrentFrame1 : State.CurrentFrame0); };
		auto GetRate = [&](int32 Slot) -> float& { return (Slot == 2) ? State.PlayRate2 : ((Slot == 1) ? State.PlayRate1 : State.PlayRate0); };
		auto GetIndex = [&](int32 Slot) -> uint8& { return (Slot == 2) ? State.Index2 : ((Slot == 1) ? State.Index1 : State.Index0); };
		auto GetLoop = [&](int32 Slot) -> bool& { return (Slot == 2) ? State.bLoop2 : ((Slot == 1) ? State.bLoop1 : State.bLoop0); };

		// Updated: Shift Cached Bounds as well (StartFrame and EndFrame added to FPerLevelAnimState)
		auto GetStart = [&](int32 Slot) -> uint16& { return (Slot == 2) ? State.StartFrame2 : ((Slot == 1) ? State.StartFrame1 : State.StartFrame0); };
		auto GetEnd = [&](int32 Slot) -> uint16& { return (Slot == 2) ? State.EndFrame2 : ((Slot == 1) ? State.EndFrame1 : State.EndFrame0); };

		GetFrame(ToSlot) = GetFrame(FromSlot);
		GetRate(ToSlot) = GetRate(FromSlot);
		GetIndex(ToSlot) = GetIndex(FromSlot);
		GetLoop(ToSlot) = GetLoop(FromSlot);
		GetStart(ToSlot) = GetStart(FromSlot);
		GetEnd(ToSlot) = GetEnd(FromSlot);
	}

	//----------------------------------------------------------------------------------
	// Inline Helpers (Data Packing / Encoding)
	//----------------------------------------------------------------------------------

	// PackData: Frame0 (16 bits), Frame1 (16 bits)
	// Param0[0]
	FORCEINLINE static float EncodeFrames01(float Frame0, float Frame1)
	{
		// Range 0-65535 for each frame
		uint32 iFrame0 = FMath::Clamp(static_cast<uint32>(Frame0), 0u, 65535u);
		uint32 iFrame1 = FMath::Clamp(static_cast<uint32>(Frame1), 0u, 65535u);

		// | Frame1 (16 bits) | Frame0 (16 bits) |
		uint32 packed = (iFrame1 << 16) | iFrame0;
		return *reinterpret_cast<float*>(&packed);
	}

	// PackData: Frame2 (16 bits), Lerp0 (8 bits), Lerp1 (8 bits)
	// Param0[1]
	FORCEINLINE static float EncodeFrame2AndLerps(uint16 Frame2, uint8 Lerp0, uint8 Lerp1)
	{
		// Range 0-65535 for Frame2
		uint32 iFrame2 = FMath::Clamp(static_cast<uint32>(Frame2), 0u, 65535u);

		// Lerps already in 0-255 range, no conversion needed
		uint32 iLerp0 = Lerp0;
		uint32 iLerp1 = Lerp1;

		// | Frame2 (16 bits) | Lerp0 (8 bits) | Lerp1 (8 bits) |
		uint32 packed = (iFrame2 << 16) | (iLerp0 << 8) | iLerp1;
		return *reinterpret_cast<float*>(&packed);
	}

	// Keep the existing Fog renderer's DP0.w ABI aligned with MassBattle_UnpackDP0W.
	// Team: 0-7, Dissolve: 8-15, LOD: 16-19, DrawLOD: 20, BeingSelect: 21, Selected: 22, SpriteFlipU: 25.
	FORCEINLINE static float EncodeDynamicParams0(int32 Team, uint8 Dissolve, int32 LOD, bool bDrawLOD, bool bBeingSelect, bool bSelected, bool bSpriteFlipU = false)
	{
		// Team: 8 bits (0-255)
		uint32 iTeam = FMath::Clamp(static_cast<uint32>(Team), 0u, 255u);

		// Dissolve: 8 bits (0-255), stored directly
		uint32 iDissolve = FMath::Clamp(static_cast<uint32>(Dissolve), 0u, 255u);

		// LODIndex: 4 bits (0-15), clamp from input (typically 0-4)
		uint32 iLOD = FMath::Clamp(static_cast<uint32>(FMath::Max(0, LOD)), 0u, 15u);

		// DrawLOD: 1 bit
		uint32 iDrawLOD = bDrawLOD ? 1u : 0u;

		// BeingSelect: 1 bit
		uint32 iBeingSelect = bBeingSelect ? 1u : 0u;

		// Selected: 1 bit
		uint32 iSelected = bSelected ? 1u : 0u;

		uint32 packed = (static_cast<uint32>(bSpriteFlipU) << 25) | (iSelected << 22) | (iBeingSelect << 21) | (iDrawLOD << 20) | (iLOD << 16) | (iDissolve << 8) | iTeam;

		return *reinterpret_cast<float*>(&packed);
	}

	// PackData: Four MaterialFx effects, each allocated 8 bits (0-255)
	FORCEINLINE static float EncodeStatusEffects(uint8 HitGlow, uint8 Frozen, uint8 Burning, uint8 Poisoned)
	{
		// Already in 0-255 range, direct packing
		uint32 packed = (static_cast<uint32>(Poisoned) << 24) |
		                (static_cast<uint32>(Burning) << 16) |
		                (static_cast<uint32>(Frozen) << 8) |
		                static_cast<uint32>(HitGlow);
		return *reinterpret_cast<float*>(&packed);
	}

	//----------------------------------------------------------------------------------
	// Entity Flags / Constants
	//----------------------------------------------------------------------------------



    UFUNCTION()
	void ReleaseRendererBoneTargets(AActor* Actor, EEndPlayReason::Type EndPlayReason)
	{
		auto ReleaseTargets = [](const auto& Targets)
		{
			// 结束骨骼位置纹理的驻留期。
			if (Targets.BonePosRT) Targets.BonePosRT->RemoveFromRoot();
			// 结束骨骼旋转纹理的驻留期。
			if (Targets.BoneRotRT) Targets.BoneRotRT->RemoveFromRoot();
			// 启用前帧位置插值时一并释放历史纹理。
			if (Targets.BonePosRT_Prev) Targets.BonePosRT_Prev->RemoveFromRoot();
			// 启用前帧旋转插值时一并释放历史纹理。
			if (Targets.BoneRotRT_Prev) Targets.BoneRotRT_Prev->RemoveFromRoot();
		};
		for (const auto& Batch : CastChecked<AMassBattleAgentRenderer>(Actor)->SpawnedRenderBatches)
		{
			ReleaseTargets(Batch.Value);
			for (const FBoneStreamRuntime& Stream : Batch.Value.ExtraBoneStreams)
			{
				ReleaseTargets(Stream);
			}
		}
	};
};
