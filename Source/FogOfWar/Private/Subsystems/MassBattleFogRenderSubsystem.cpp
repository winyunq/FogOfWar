// Copyright Winyunq, 2025. All Rights Reserved.
// Commercial extension: see COMMERCIAL_FEATURE_LICENSE.md.

#include "Subsystems/MassBattleFogRenderSubsystem.h"

#include "FogOfWarModule.h"
namespace
{
	void AdvanceFogRevision(uint32& Revision)
	{
		// 渲染工作集保留版本 0 表示尚未发布。
		if (++Revision == 0) ++Revision;
	}

	void BuildFriendlyTeamMask(
		const int32 ViewingTeamIndex,
		const TConstArrayView<int32> FriendlyTeamIndices,
		TArray<uint32>& OutMaskWords,
		int32& OutFriendlyTeamCount)
	{
		OutMaskWords.Init(0u, UMassBattleFogRenderSubsystem::TeamWordCount);
		OutFriendlyTeamCount = 0;

		auto AddFriendlyTeam = [&OutMaskWords, &OutFriendlyTeamCount](const int32 TeamIndex)
		{
			// 旁观和未分配阵营不贡献共享视野。
			if (TeamIndex < 0 || TeamIndex >= UMassBattleFogRenderSubsystem::TeamCount)
			{
				return;
			}

			const uint32 Team = static_cast<uint32>(TeamIndex);
			uint32& Word = OutMaskWords[Team >> 5u];
			const uint32 Bit = 1u << (Team & 31u);
			// 同一队伍即使同时列为本方和友军，也只贡献一次视野计数。
			if ((Word & Bit) == 0u)
			{
				Word |= Bit;
				++OutFriendlyTeamCount;
			}
		};

		AddFriendlyTeam(ViewingTeamIndex);
		for (const int32 TeamIndex : FriendlyTeamIndices)
		{
			AddFriendlyTeam(TeamIndex);
		}
	}
}

bool UMassBattleFogRenderSubsystem::SetFriendlyTeamMask(const TConstArrayView<int32> InFriendlyTeamIndices)
{
	TArray<uint32> NewFriendlyTeamMaskWords;
	int32 NewFriendlyTeamCount = 0;
	BuildFriendlyTeamMask(
		ViewingTeamIndex,
		InFriendlyTeamIndices,
		NewFriendlyTeamMaskWords,
		NewFriendlyTeamCount);

	const bool bTeamMaskChanged = FriendlyTeamMaskWords != NewFriendlyTeamMaskWords;
	FriendlyTeamMaskWords = MoveTemp(NewFriendlyTeamMaskWords);
	FriendlyTeamCount = NewFriendlyTeamCount;
	return bTeamMaskChanged;
}

void UMassBattleFogRenderSubsystem::SetViewingTeamIndices(const TArray<int32>& InViewingTeamIndices)
{
	// 同盟关系没变时保留当前遮罩与已收集样本。
	if (!SetFriendlyTeamMask(InViewingTeamIndices))
	{
		return;
	}

	++VisionRevision;
	bMaskReady = false;
	RequestVisionSourceCollection();
	bMinimapSnapshotCollectionRequested = true;
	AdvanceFogRevision(RenderWorkSetRevision);
}

void UMassBattleFogRenderSubsystem::SetLocalPlayerTeamIndex(const int32 InTeamIndex)
{
	const int32 NewViewingTeamIndex = FMath::Clamp(InTeamIndex, 0, TeamCount - 1);
	// 重复设置相同观察阵营时保留已选择的共享视野。
	if (ViewingTeamIndex == NewViewingTeamIndex)
	{
		return;
	}

	ViewingTeamIndex = NewViewingTeamIndex;
	SetViewingTeamIndices(TArray<int32>());
}

void UMassBattleFogRenderSubsystem::Configure(
	const bool bInSceneActive,
	const bool bInDebugRevealAll,
	const float InVisionRadiusUU,
	const float InFogOpacity,
	const FVector2D& InMaskWorldMin,
	const FVector2D& InMaskCellSize,
	const FIntPoint& InMaskDimensions,
	const FVector2D& InRenderCullWorldMin,
	const FVector2D& InRenderCullWorldMax,
	const float InAttackRevealDuration,
	const float InUnitVisibilityConvergenceRateHz,
	const float InUnitVisibilityRemovalDelay)
{
	const bool bRenderModeChanged = bActive != bInSceneActive
		|| bDebugRevealAll != bInDebugRevealAll;
	const float OldVisionRadiusUU = VisionRadiusUU;
	bActive = bInSceneActive;
	bDebugRevealAll = bInDebugRevealAll;
	VisionRadiusUU = FMath::Max(0.0f, InVisionRadiusUU);
	FogOpacity = FMath::Clamp(InFogOpacity, 0.0f, 1.0f);
	AttackRevealDuration = FMath::Max(0.0f, InAttackRevealDuration);
	UnitVisibilityConvergenceRateHz = FMath::Max(0.0f, InUnitVisibilityConvergenceRateHz);
	UnitVisibilityRemovalDelay = FMath::Max(0.0f, InUnitVisibilityRemovalDelay);

	const bool bVisionDefinitionChanged = OldVisionRadiusUU != VisionRadiusUU || bRenderModeChanged;
	// 视野半径、全图显示或启停状态改变时，旧遮罩不能再决定单位可见性。
	if (bVisionDefinitionChanged)
	{
		++VisionRevision;
		bMaskReady = false;
		bMinimapSnapshotCollectionRequested = true;
	}

	const FVector2D RequestedCellSize(
		FMath::Max(1.0, InMaskCellSize.X),
		FMath::Max(1.0, InMaskCellSize.Y));
	const FIntPoint RequestedDimensions(
		FMath::Max(1, InMaskDimensions.X),
		FMath::Max(1, InMaskDimensions.Y));
	const FVector2D NewVisionCollectionWorldMin = InMaskWorldMin;
	const FVector2D NewVisionCollectionWorldMax = InMaskWorldMin + FVector2D(
		RequestedDimensions.X * RequestedCellSize.X,
		RequestedDimensions.Y * RequestedCellSize.Y);
	const bool bVisionCollectionWindowChanged = NewVisionCollectionWorldMin != VisionCollectionWorldMin
		|| NewVisionCollectionWorldMax != VisionCollectionWorldMax;
	const bool bRenderCullWindowChanged = InRenderCullWorldMin != RenderCullWorldMin
		|| InRenderCullWorldMax != RenderCullWorldMax;
	VisionCollectionWorldMin = InMaskWorldMin;
	VisionCollectionWorldMax = NewVisionCollectionWorldMax;
	RenderCullWorldMin = InRenderCullWorldMin;
	RenderCullWorldMax = InRenderCullWorldMax;
	// 观察窗口或视野定义变化时必须采集新一轮友军位置。
	if (bVisionDefinitionChanged || bVisionCollectionWindowChanged)
	{
		RequestVisionSourceCollection();
	}
	// 显示模式或可见范围变化后，渲染器需要重建可绘制单位集。
	if (bVisionDefinitionChanged
		|| bVisionCollectionWindowChanged || bRenderCullWindowChanged)
	{
		AdvanceFogRevision(RenderWorkSetRevision);
	}

	// Requested render layout is deliberately not installed here. The CPU keeps
	// using the last completed asynchronous GPU generation while a camera-local
	// window is being redrawn. UpdateGpuVisibilityStates atomically publishes the
	// new bytes and their matching layout.

	// 停用迷雾时结束旧观察者的样本和暴露记录。
	if (!bActive)
	{
		AttackReveals.Reset();
		bVisionSourceCollectionRequested = false;
		VisibilityStateCells.Reset();
		bMaskReady = false;
	}
}

void UMassBattleFogRenderSubsystem::UpdateGpuVisibilityStates(
	TArray<uint8>&& InVisibilityStates,
	const FIntPoint& InDimensions,
	const FVector2D& InWorldMin,
	const FVector2D& InCellSize)
{
	MaskDimensions = InDimensions;
	MaskWorldMin = InWorldMin;
	MaskCellSize = InCellSize;
	VisibilityStateCells = MoveTemp(InVisibilityStates);
	bMaskReady = true;
	++MaskGeneration;
	AdvanceFogRevision(RenderWorkSetRevision);
}

uint8 UMassBattleFogRenderSubsystem::GetUnitVisibilityState(
	const int32 TeamIndex,
	const FVector& WorldLocation,
	const bool bAttackRevealed) const
{
	// 迷雾关闭时所有单位获得完整可见性。
	if (!bActive)
	{
		return 3u;
	}
	// 相机裁剪窗口外的单位不进入本次渲染。
	if (!IsInsideRequestedCameraWindow(WorldLocation))
	{
		return 0u;
	}
	return GetVisibilityInWindow(IsFriendlyTeam(TeamIndex), WorldLocation, bAttackRevealed);
}

uint8 UMassBattleFogRenderSubsystem::GetVisibilityInWindow(
	const bool bFriendly, const FVector& WorldLocation, const bool bAttackRevealed) const
{
	// 本方与盟友始终拥有完整视野，调试全开模式同样处理。
	if (bDebugRevealAll || bFriendly)
	{
		return 3u;
	}

	uint8 State = 0u;
	// GPU 交付遮罩前不授予敌方单位地形视野。
	if (bMaskReady)
	{
		const int32 CellIndex = WorldToMaskIndex(WorldLocation);
		// During a camera-local layout handoff, retain an out-of-old-map unit for
		// one generation without making it visible.
		State = VisibilityStateCells.IsValidIndex(CellIndex)
			? FMath::Min<uint8>(VisibilityStateCells[CellIndex], 3u)
			: 1u;
	}

	// 攻击暴露只抬高当前单位的显示等级，不修改地形遮罩。
	return FMath::Max<uint8>(State, bAttackRevealed ? 2u : 0u);
}

bool UMassBattleFogRenderSubsystem::IsInsideRenderWindow(const FVector& WorldLocation) const
{
	return !bActive || IsInsideRequestedCameraWindow(WorldLocation);
}

bool UMassBattleFogRenderSubsystem::IsFriendlyTeam(const int32 TeamIndex) const
{
	// 没有参与共享视野的阵营不能凭空成为友军。
	if (TeamIndex < 0 || TeamIndex >= TeamCount || FriendlyTeamMaskWords.Num() != TeamWordCount)
	{
		return false;
	}
	const uint32 UnsignedTeam = static_cast<uint32>(TeamIndex);
	return (FriendlyTeamMaskWords[UnsignedTeam >> 5u] & (1u << (UnsignedTeam & 31u))) != 0u;
}

bool UMassBattleFogRenderSubsystem::ConsumeVisionSourceCollectionRequest()
{
	const bool bRequested = bVisionSourceCollectionRequested;
	bVisionSourceCollectionRequested = false;
	return bRequested && OnVisionSourcesReady.IsBound();
}

bool UMassBattleFogRenderSubsystem::ShouldCollectVisionSource(const FVector& WorldLocation) const
{
	const double Radius = FMath::Max(0.0f, VisionRadiusUU);
	return WorldLocation.X + Radius >= VisionCollectionWorldMin.X
		&& WorldLocation.Y + Radius >= VisionCollectionWorldMin.Y
		&& WorldLocation.X - Radius <= VisionCollectionWorldMax.X
		&& WorldLocation.Y - Radius <= VisionCollectionWorldMax.Y;
}

bool UMassBattleFogRenderSubsystem::ConsumeMinimapSnapshotCollectionRequest()
{
	const bool bWasRequested = bMinimapSnapshotCollectionRequested;
	bMinimapSnapshotCollectionRequested = false;
	return bWasRequested && OnMinimapSnapshotReady.IsBound();
}

void UMassBattleFogRenderSubsystem::NotifyAttackReveals(
	const TConstArrayView<FMassBattleFogAttackRevealObservation> Observations,
	const double WorldTimeSeconds)
{
	// 关闭迷雾或将暴露时长设为零时不建立暴露记录。
	if (!bActive || AttackRevealDuration <= 0.0f)
	{
		return;
	}
	const double ExpiresAtWorldTime = WorldTimeSeconds + AttackRevealDuration;
	for (const FMassBattleFogAttackRevealObservation& Observation : Observations)
	{
		FAttackRevealState& State = AttackReveals.FindOrAdd(Observation.Entity);
		State.WorldLocation = Observation.WorldLocation;
		State.TeamIndex = Observation.TeamIndex;
		State.ExpiresAtWorldTime = FMath::Max(State.ExpiresAtWorldTime, ExpiresAtWorldTime);
	}
}

void UMassBattleFogRenderSubsystem::PruneExpiredAttackReveals(const double WorldTimeSeconds)
{
	for (auto It = AttackReveals.CreateIterator(); It; ++It)
	{
		// 暴露时间结束后，标记在场景和小地图中同时失效。
		if (It.Value().ExpiresAtWorldTime < WorldTimeSeconds)
		{
			It.RemoveCurrent();
		}
	}
}

bool UMassBattleFogRenderSubsystem::IsAttackRevealActive(const FMassEntityHandle& Entity) const
{
	return AttackReveals.Contains(Entity);
}

void UMassBattleFogRenderSubsystem::AppendAttackRevealMarkers(
	const double WorldTimeSeconds,
	TArray<FVector4f>& OutMarkers)
{
	for (auto It = AttackReveals.CreateIterator(); It; ++It)
	{
		// 暴露时间结束后，标记在场景和小地图中同时失效。
		if (It.Value().ExpiresAtWorldTime < WorldTimeSeconds)
		{
			It.RemoveCurrent();
			continue;
		}
		const FAttackRevealState& State = It.Value();
		const uint32 PackedTeam = static_cast<uint32>(FMath::Clamp(State.TeamIndex, 0, TeamCount - 1));
		float PackedTeamAsFloat = 0.0f;
		FMemory::Memcpy(&PackedTeamAsFloat, &PackedTeam, sizeof(PackedTeamAsFloat));
		OutMarkers.Add(FVector4f(FVector3f(State.WorldLocation), PackedTeamAsFloat));
	}
}

int32 UMassBattleFogRenderSubsystem::WorldToMaskIndex(const FVector& WorldLocation) const
{
	const int32 X = FMath::FloorToInt((WorldLocation.X - MaskWorldMin.X) / MaskCellSize.X);
	const int32 Y = FMath::FloorToInt((WorldLocation.Y - MaskWorldMin.Y) / MaskCellSize.Y);
	// 相机滚动期间，新视口中的单位可落在上一张遮罩之外。
	if (X < 0 || Y < 0 || X >= MaskDimensions.X || Y >= MaskDimensions.Y)
	{
		return INDEX_NONE;
	}
	return Y * MaskDimensions.X + X;
}

bool UMassBattleFogRenderSubsystem::IsInsideRequestedCameraWindow(const FVector& WorldLocation) const
{
	return WorldLocation.X >= RenderCullWorldMin.X
		&& WorldLocation.Y >= RenderCullWorldMin.Y
		&& WorldLocation.X <= RenderCullWorldMax.X
		&& WorldLocation.Y <= RenderCullWorldMax.Y;
}
