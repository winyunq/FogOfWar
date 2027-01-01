// Copyright Winyunq, 2025. All Rights Reserved.
// Commercial extension: see COMMERCIAL_FEATURE_LICENSE.md.

#include "MassBattleFrameFogOfWar.h"
#include "MassBattleFrameFogSceneViewExtension.h"
#include "MassBattleFogCadence.h"
#include "Subsystems/MassBattleSubsystem.h"

#include "Components/SceneComponent.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/GameViewportClient.h"
#include "Engine/LocalPlayer.h"
#include "SceneView.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Camera/PlayerCameraManager.h"
#include "GameFramework/PlayerController.h"
#include "HAL/PlatformTime.h"
#include "Minimap/MapPackageProfilePaths.h"
#include "Minimap/MapRegion.h"
#include "Misc/ConfigCacheIni.h"
#include "SceneViewExtension.h"
#include "Subsystems/MassBattleFogRenderSubsystem.h"
#include "Subsystems/MassBattleHashGridSubsystem.h"

DEFINE_LOG_CATEGORY_STATIC(LogMassBattleFrameFog, Log, All);

namespace
{
	constexpr float SceneFogFallbackMapSizeUU = 65536.0f;
	const TCHAR* MapRegionSection = TEXT("MapRegion");

	FString GetSceneFogMapRegionPath(const UWorld* World)
	{
		return MassBattleMapProfilePaths::GetMapRegionIniPath(World);
	}

}

AMassBattleFrameFogOfWar::AMassBattleFrameFogOfWar()
{
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = false;

	SceneRoot = CreateDefaultSubobject<USceneComponent>(TEXT("SceneRoot"));
	RootComponent = SceneRoot;
}

void AMassBattleFrameFogOfWar::BeginPlay()
{
	Super::BeginPlay();
	ActivateMassBattleFrameFog();
}

void AMassBattleFrameFogOfWar::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	DeactivateMassBattleFrameFog();
	Super::EndPlay(EndPlayReason);
}

void AMassBattleFrameFogOfWar::Tick(const float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);

	// 暂停时仍可移动镜头。只有视口移出已覆盖区域时 Configure 才要求重采样。
	EnsureWorldVisibilityMask();
	ConfigureRenderFilter();
}

void AMassBattleFrameFogOfWar::HandleBattleFrame(float StepSeconds, int32 Tick)
{
	bForceLogicMaskUpdate |= LogicMaskUpdateRateHz > 0.0f
		&& UE::FogOfWar::IsSampleFrame(Tick, StepSeconds, LogicMaskUpdateRateHz);
	// 一次渲染包含多个逻辑步时只取最终位置，遮罩随下一次场景采样提交。
	if (FogUpdateRateHz <= 0.0f || UE::FogOfWar::IsSampleFrame(Tick, StepSeconds, FogUpdateRateHz))
	{
		Filter->RequestVisionSourceCollection();
	}
}

void AMassBattleFrameFogOfWar::ActivateMassBattleFrameFog()
{
	// 重复激活不重建渲染扩展，保留当前正在读回的视野。
	if (bFogActive)
	{
		return;
	}

	SceneViewExtension = FSceneViewExtensions::NewExtension<FMassBattleFrameFogSceneViewExtension>();

	Filter = GetWorld()->GetSubsystem<UMassBattleFogRenderSubsystem>();
	Battle = GetWorld()->GetSubsystem<UMassBattleSubsystem>();
	Battle->MassBattleTick.AddUniqueDynamic(this, &ThisClass::HandleBattleFrame);
	Filter->OnVisionSourcesReady.BindUObject(this, &ThisClass::UploadVisionSources);
	ResolveMapBounds();
	bFogActive = true;
	bForceLogicMaskUpdate = true;
	PrimaryActorTick.SetTickFunctionEnable(true);
	PushMassBattleFrameFogParameters();
}

void AMassBattleFrameFogOfWar::DeactivateMassBattleFrameFog()
{
	bFogActive = false;
	bForceLogicMaskUpdate = true;
	PrimaryActorTick.SetTickFunctionEnable(false);
	// 结束本次场景的采样订阅，世界销毁后不再访问其子系统。
	if (Battle.IsValid()) Battle->MassBattleTick.RemoveDynamic(this, &ThisClass::HandleBattleFrame);
	// 只有当前场景的视野提供者负责清空共享滤镜。
	if (Filter.IsValid() && Filter->OnVisionSourcesReady.IsBoundToObject(this))
	{
		Filter->OnVisionSourcesReady.Unbind();
		ConfigureRenderFilter();
	}
	Filter.Reset();
	Battle.Reset();

	// 蓝图可先关闭迷雾再结束对局，只释放本次激活创建的扩展。
	if (SceneViewExtension.IsValid())
	{
		SceneViewExtension->Release_GameThread();
		SceneViewExtension.Reset();
	}
}

void AMassBattleFrameFogOfWar::PushMassBattleFrameFogParameters()
{
	// 未开启迷雾时，属性变化只保存设置，不生成新的视野帧。
	if (!bFogActive)
	{
		return;
	}

	EnsureWorldVisibilityMask();
	ConfigureRenderFilter();
	Filter->RequestVisionSourceCollection();
}

void AMassBattleFrameFogOfWar::UploadVisionSources(TArray<FVector4f> VisionSourceSamples, double SourceWorldTimeSeconds)
{
	const double StartSeconds = FPlatformTime::Seconds();
	LastPerfStats.SourceCount = VisionSourceSamples.Num();
	LastPerfStats.BatchCount = 0;
	const uint32 Revision = Filter->GetVisionRevision();
	const bool bUpdateLogicMask = bWorldMaskLayoutValid
		&& (bForceLogicMaskUpdate || LogicMaskUpdateRateHz <= 0.0f || SubmittedVisionRevision != Revision);

	FMassBattleFrameFogSceneUploadData SceneUpload;
	SceneUpload.VisionSourceSamples = MoveTemp(VisionSourceSamples);
	SceneUpload.VisionRadiusUU = FMath::Max(0.0f, TemporaryVisionRadius);
	SceneUpload.FogColorGrade = FVector4f(FogTint.R, FogTint.G, FogTint.B, FMath::Clamp(FogSaturation, 0.0f, 1.0f));
	SceneUpload.SceneProjectionPlaneZ = SceneFogProjectionPlaneZ;
	SceneUpload.MaxSourcePredictionSeconds = FMath::Max(0.0f, SceneFogSourcePredictionMaxSeconds);
	SceneUpload.SourceSampleWorldTimeSeconds = SourceWorldTimeSeconds;
	SceneUpload.UploadWorldTimeSeconds = GetWorld()->GetTimeSeconds();
	SceneUpload.WorldMaskMin = WorldMaskMin;
	SceneUpload.WorldMaskSize = WorldMaskSize;
	SceneUpload.WorldMaskDimensions = WorldMaskDimensions;
	// 视野图按逻辑帧提交。读回任务只会向发起这次绘制的观察者交付结果。
	if (bUpdateLogicMask)
	{
		SceneUpload.WorldMaskResource = WorldVisibilityMask->GameThread_GetRenderTargetResource();
		SceneUpload.OnMaskReady = [Owner = TWeakObjectPtr<AMassBattleFrameFogOfWar>(this), Revision,
			Dimensions = WorldMaskDimensions, Min = WorldMaskMin, CellSize = WorldMaskCellSize](TArray<uint8>&& Cells)
		{
			auto* Fog = Owner.Get();
			// GPU 执行期间可以结束对局、切换观察阵营或移动镜头，旧图只属于原观察窗口。
			if (Fog && Fog->bFogActive && Fog->Filter->GetVisionRevision() == Revision
				&& Fog->WorldMaskDimensions == Dimensions && Fog->WorldMaskMin == Min && Fog->WorldMaskCellSize == CellSize)
			{
				Fog->Filter->UpdateGpuVisibilityStates(MoveTemp(Cells), Dimensions, Min, CellSize);
			}
		};
		SubmittedVisionRevision = Revision;
		bForceLogicMaskUpdate = false;
	}
	SceneUpload.bEnabled = bFogActive;
	SceneUpload.bDebug = bFogDebug;
	SceneUpload.bDebugRevealAll = bDebugRevealAll;
	SceneViewExtension->Upload_GameThread(MoveTemp(SceneUpload));

	LastPerfStats.ArrayUploadMs = static_cast<float>((FPlatformTime::Seconds() - StartSeconds) * 1000.0);
	LastPerfStats.ParameterPushMs = LastPerfStats.ArrayUploadMs;
	LastPerfStats.ParameterPushCount++;
	LastPerfStats.bSceneGpuPathActive = SceneViewExtension.IsValid();
	const int32 PerfViewingTeamIndex = Filter->GetLocalPlayerTeamIndex();
	LastPerfStats.MaskGeneration = static_cast<int32>(Filter->GetMaskGeneration());
	LastPerfStats.bVisibilityMaskReady = Filter->IsMaskReady();
	LastPerfStats.bUnitFilterActive = Filter->IsFilteringActive();
	LastPerfStats.ActiveProxyCount = Filter->GetActiveProxyCount();
	LastPerfStats.NiagaraUploadElementCount = Filter->GetUploadedElementCount();

	// 只有显式开启日志时，才按配置间隔输出迷雾性能数据。
	if (bEnablePerformanceStats && bLogPerformanceToOutputLog && GetWorld()->GetTimeSeconds() - LastPerformanceLogTime >= PerformanceLogInterval)
	{
		UE_LOG(LogMassBattleFrameFog, Log,
			TEXT("[FogOfWarPerf][MassBattleFrameFog] ParameterPush=%.3fms ArrayUpload=%.3fms Sources=%d Batches=%d ActiveProxies=%d NiagaraElements=%d SceneGPU=%s Filter=%s MaskReady=%s MaskGen=%d SceneRateHz=%.3f LogicRateHz=%.3f LogicMask=%dx%d Radius=%.1f Team=%d"),
			LastPerfStats.ParameterPushMs,
			LastPerfStats.ArrayUploadMs,
			LastPerfStats.SourceCount,
			LastPerfStats.BatchCount,
			LastPerfStats.ActiveProxyCount,
			LastPerfStats.NiagaraUploadElementCount,
			LastPerfStats.bSceneGpuPathActive ? TEXT("yes") : TEXT("no"),
			LastPerfStats.bUnitFilterActive ? TEXT("yes") : TEXT("no"),
			LastPerfStats.bVisibilityMaskReady ? TEXT("yes") : TEXT("no"),
			LastPerfStats.MaskGeneration,
			FogUpdateRateHz,
			LogicMaskUpdateRateHz,
			WorldMaskDimensions.X,
			WorldMaskDimensions.Y,
			TemporaryVisionRadius,
			PerfViewingTeamIndex);
		LastPerformanceLogTime = GetWorld()->GetTimeSeconds();
	}
}

void AMassBattleFrameFogOfWar::SetTemporaryVisionRadius(const float InRadius)
{
	TemporaryVisionRadius = FMath::Max(0.0f, InRadius);
	bForceLogicMaskUpdate = true;
	PushMassBattleFrameFogParameters();
}

void AMassBattleFrameFogOfWar::SetFogOpacity(const float InOpacity)
{
	FogOpacity = FMath::Clamp(InOpacity, 0.0f, 1.0f);
	if (bFogActive) ConfigureRenderFilter();
}

void AMassBattleFrameFogOfWar::SetFogDebug(const bool bInDebug)
{
	bFogDebug = bInDebug;
	PushMassBattleFrameFogParameters();
}

void AMassBattleFrameFogOfWar::SetDebugRevealAll(const bool bInRevealAll)
{
	bDebugRevealAll = bInRevealAll;
	bForceLogicMaskUpdate = true;
	PushMassBattleFrameFogParameters();
}

void AMassBattleFrameFogOfWar::ConfigureRenderFilter()
{
	Filter->Configure(
		bFogActive,
		bDebugRevealAll,
		TemporaryVisionRadius,
		FogOpacity,
		WorldMaskMin,
		WorldMaskCellSize,
		WorldMaskDimensions,
		CameraRenderCullMin,
		CameraRenderCullMax,
		AttackRevealDuration,
		UnitVisibilityConvergenceRateHz,
		UnitVisibilityRemovalDelay);
	SceneViewExtension->FogOpacity.store(Filter->GetFogOpacity(), std::memory_order_relaxed);
}

void AMassBattleFrameFogOfWar::ResolveMapBounds()
{
	UWorld* World = GetWorld();
	MapRegion.Reset();
	FVector2D RegionMin(-SceneFogFallbackMapSizeUU * 0.5, -SceneFogFallbackMapSizeUU * 0.5);
	FVector2D RegionMax(SceneFogFallbackMapSizeUU * 0.5, SceneFogFallbackMapSizeUU * 0.5);
	bool bFoundWorldRegion = false;
	for (TActorIterator<AMapRegion> It(World); It; ++It)
	{
		AMapRegion* Region = *It;
		const FBoxSphereBounds Bounds = Region->RegionComponent->Bounds;
		// 优先使用关卡中有实际面积的地图区域。
		if (Bounds.BoxExtent.X > 0.0 && Bounds.BoxExtent.Y > 0.0)
		{
			RegionMin = FVector2D(Bounds.Origin.X - Bounds.BoxExtent.X, Bounds.Origin.Y - Bounds.BoxExtent.Y);
			RegionMax = FVector2D(Bounds.Origin.X + Bounds.BoxExtent.X, Bounds.Origin.Y + Bounds.BoxExtent.Y);
			MapRegion = Region;
			bFoundWorldRegion = true;
			break;
		}
	}

	// 没有区域演员的地图从地图配置读取边界。
	if (!bFoundWorldRegion)
	{
		FConfigFile Config;
		Config.Read(GetSceneFogMapRegionPath(World));
		float OriginX = static_cast<float>(RegionMin.X);
		float OriginY = static_cast<float>(RegionMin.Y);
		float SizeX = SceneFogFallbackMapSizeUU;
		float SizeY = SceneFogFallbackMapSizeUU;
		Config.GetFloat(MapRegionSection, TEXT("OriginX"), OriginX);
		Config.GetFloat(MapRegionSection, TEXT("OriginY"), OriginY);
		Config.GetFloat(MapRegionSection, TEXT("SizeX"), SizeX);
		Config.GetFloat(MapRegionSection, TEXT("SizeY"), SizeY);
		RegionMin = FVector2D(OriginX, OriginY);
		RegionMax = RegionMin + FVector2D(FMath::Max(1.0f, SizeX), FMath::Max(1.0f, SizeY));
	}

	MapMinimum = RegionMin;
	MapMaximum = RegionMax;
}

void AMassBattleFrameFogOfWar::UpdateGroundCorners(APlayerController* Player)
{
	ULocalPlayer* Local = Player ? Player->GetLocalPlayer() : nullptr;
	FSceneViewProjectionData Projection;
	// 没有本地视口时按相机中心覆盖战场，不能沿用已关闭窗口的地面范围。
	if (!Local || !Local->ViewportClient || !Local->GetProjectionData(Local->ViewportClient->Viewport, Projection))
	{
		GroundCorners.Reset();
		CachedViewRect = FIntRect(0, 0, 0, 0);
		return;
	}

	const FIntRect Rect = Projection.GetConstrainedViewRect();
	const FMatrix ViewProjection = Projection.ComputeViewProjectionMatrix();
	// 镜头、视口和战场平面相同，四个地面交点也相同。
	if (Rect == CachedViewRect && ViewProjection == CachedViewProjection
		&& SceneFogProjectionPlaneZ == CachedProjectionPlaneZ) return;

	CachedViewRect = Rect;
	CachedViewProjection = ViewProjection;
	CachedProjectionPlaneZ = SceneFogProjectionPlaneZ;
	GroundCorners.Reset();
	const FMatrix Inverse = ViewProjection.InverseFast();
	const FVector2D Corners[] = {
		FVector2D(Rect.Min.X, Rect.Min.Y), FVector2D(Rect.Max.X, Rect.Min.Y),
		FVector2D(Rect.Min.X, Rect.Max.Y), FVector2D(Rect.Max.X, Rect.Max.Y)
	};
	for (const auto& Corner : Corners)
	{
		FVector Origin, Direction;
		FSceneView::DeprojectScreenToWorld(Corner, Rect, Inverse, Origin, Direction);
		// 与地面平行的射线不定义战场边界。
		if (FMath::Abs(Direction.Z) <= UE_SMALL_NUMBER) continue;
		const double Distance = (SceneFogProjectionPlaneZ - Origin.Z) / Direction.Z;
		// 只有位于镜头前方的地面交点参与视野裁剪。
		if (Distance > 0.0) GroundCorners.Add(FVector2D(Origin + Direction * Distance));
	}
}

bool AMassBattleFrameFogOfWar::ResolveWorldMaskLayout()
{
	UWorld* World = GetWorld();
	const UMassBattleHashGridSubsystem* HashGrid = World->GetSubsystem<UMassBattleHashGridSubsystem>();
	// 逻辑视野与单位网格共用坐标系，网格就绪前不发布地图布局。
	if (!HashGrid)
	{
		return false;
	}

	// 地图范围随关卡确定。运行中修改盒体尺寸时读取已有组件，不重新搜索世界或读取 ini。
	FVector2D RegionMin = MapMinimum;
	FVector2D RegionMax = MapMaximum;
	// 编辑器地图使用区域组件，纯配置地图使用激活时读取的边界。
	if (const AMapRegion* Region = MapRegion.Get())
	{
		const FBoxSphereBounds& Bounds = Region->RegionComponent->Bounds;
		RegionMin = FVector2D(Bounds.Origin - Bounds.BoxExtent);
		RegionMax = FVector2D(Bounds.Origin + Bounds.BoxExtent);
	}

	const FVector2D GridOrigin(HashGrid->GridOrigin.X, HashGrid->GridOrigin.Y);
	const FVector2D CellSize(
		FMath::Max(1.0, HashGrid->AgentCellSize.X),
		FMath::Max(1.0, HashGrid->AgentCellSize.Y));

	FVector2D RequiredMin = RegionMin;
	FVector2D RequiredMax = RegionMax;
	{
		APlayerController* PlayerController = World->GetFirstPlayerController();
		UpdateGroundCorners(PlayerController);
		bool bHasUsableGroundFootprint = false;
		// 至少需要两个地面交点才能围出视野矩形。
		if (GroundCorners.Num() >= 2)
		{
			RequiredMin = GroundCorners[0];
			RequiredMax = GroundCorners[0];
			for (const FVector2D& Corner : GroundCorners)
			{
				RequiredMin.X = FMath::Min(RequiredMin.X, Corner.X);
				RequiredMin.Y = FMath::Min(RequiredMin.Y, Corner.Y);
				RequiredMax.X = FMath::Max(RequiredMax.X, Corner.X);
				RequiredMax.Y = FMath::Max(RequiredMax.Y, Corner.Y);
			}
			bHasUsableGroundFootprint = RequiredMax.X - RequiredMin.X > 1.0
				&& RequiredMax.Y - RequiredMin.Y > 1.0;
		}
		// 视线越过地平线时用相机周围的预设范围更新视野。
		if (!bHasUsableGroundFootprint)
		{
			const FVector CameraLocation = PlayerController && PlayerController->PlayerCameraManager
				? PlayerController->PlayerCameraManager->GetCameraLocation()
				: FVector::ZeroVector;
			const FVector2D HalfExtent(FMath::Max(1.0f, CameraMaskFallbackHalfExtentUU));
			RequiredMin = FVector2D(CameraLocation.X, CameraLocation.Y) - HalfExtent;
			RequiredMax = FVector2D(CameraLocation.X, CameraLocation.Y) + HalfExtent;
		}

		// One HashGrid cell is the complete spatial broad-phase guard. The former
		// multi-cell + 1200 uu visual padding kept off-screen friendly units in the
		// heavy Active query and traded frame time for smoother transitions.
		const double RenderCullMargin = FMath::Max(CellSize.X, CellSize.Y);
		const double CullRecenterGuard = FMath::Max(
			FMath::Max(CellSize.X, CellSize.Y),
			RenderCullMargin * 0.5);
		const bool bExistingCullInsideRegion = bCameraRenderCullInitialized
			&& CameraRenderCullMin.X >= RegionMin.X
			&& CameraRenderCullMin.Y >= RegionMin.Y
			&& CameraRenderCullMax.X <= RegionMax.X
			&& CameraRenderCullMax.Y <= RegionMax.Y;
		const bool bFootprintInsideCullGuard = bExistingCullInsideRegion
			&& RequiredMin.X >= CameraRenderCullMin.X + CullRecenterGuard
			&& RequiredMin.Y >= CameraRenderCullMin.Y + CullRecenterGuard
			&& RequiredMax.X <= CameraRenderCullMax.X - CullRecenterGuard
			&& RequiredMax.Y <= CameraRenderCullMax.Y - CullRecenterGuard;
		// 相机离开缓冲带后才重建单位裁剪窗口。
		if (!bFootprintInsideCullGuard)
		{
			// Snap the broad-phase window to HashGrid cells and retain it until the
			// camera crosses an inner guard. Sub-cell camera motion must not trigger
			// a serial HashGrid + visibility refresh every 24 Hz update.
			const FVector2D DesiredCullMin = RequiredMin - FVector2D(RenderCullMargin);
			const FVector2D DesiredCullMax = RequiredMax + FVector2D(RenderCullMargin);
			CameraRenderCullMin.X = GridOrigin.X
				+ FMath::FloorToDouble((DesiredCullMin.X - GridOrigin.X) / CellSize.X) * CellSize.X;
			CameraRenderCullMin.Y = GridOrigin.Y
				+ FMath::FloorToDouble((DesiredCullMin.Y - GridOrigin.Y) / CellSize.Y) * CellSize.Y;
			CameraRenderCullMax.X = GridOrigin.X
				+ FMath::CeilToDouble((DesiredCullMax.X - GridOrigin.X) / CellSize.X) * CellSize.X;
			CameraRenderCullMax.Y = GridOrigin.Y
				+ FMath::CeilToDouble((DesiredCullMax.Y - GridOrigin.Y) / CellSize.Y) * CellSize.Y;
			CameraRenderCullMin.X = FMath::Max(CameraRenderCullMin.X, RegionMin.X);
			CameraRenderCullMin.Y = FMath::Max(CameraRenderCullMin.Y, RegionMin.Y);
			CameraRenderCullMax.X = FMath::Min(CameraRenderCullMax.X, RegionMax.X);
			CameraRenderCullMax.Y = FMath::Min(CameraRenderCullMax.Y, RegionMax.Y);
			bCameraRenderCullInitialized = true;
		}

		const double Margin = FMath::Max(0.0f, TemporaryVisionRadius) + RenderCullMargin;
		RequiredMin -= FVector2D(Margin);
		RequiredMax += FVector2D(Margin);
		RequiredMin.X = FMath::Max(RequiredMin.X, RegionMin.X);
		RequiredMin.Y = FMath::Max(RequiredMin.Y, RegionMin.Y);
		RequiredMax.X = FMath::Min(RequiredMax.X, RegionMax.X);
		RequiredMax.Y = FMath::Min(RequiredMax.Y, RegionMax.Y);
	}

	const int64 RequiredMinCellX = FMath::FloorToInt64((RequiredMin.X - GridOrigin.X) / CellSize.X);
	const int64 RequiredMinCellY = FMath::FloorToInt64((RequiredMin.Y - GridOrigin.Y) / CellSize.Y);
	const int64 RequiredMaxCellX = FMath::CeilToInt64((RequiredMax.X - GridOrigin.X) / CellSize.X);
	const int64 RequiredMaxCellY = FMath::CeilToInt64((RequiredMax.Y - GridOrigin.Y) / CellSize.Y);
	const int64 RequiredWidth = RequiredMaxCellX - RequiredMinCellX;
	const int64 RequiredHeight = RequiredMaxCellY - RequiredMinCellY;
	// 视野与地图没有交集时不绘制地面遮罩。
	if (RequiredWidth <= 0 || RequiredHeight <= 0)
	{
		return false;
	}

	int64 MinCellX = RequiredMinCellX;
	int64 MinCellY = RequiredMinCellY;
	int64 Width = RequiredWidth;
	int64 Height = RequiredHeight;
	{
		const int64 GuardCells = FMath::Max(1, CameraMaskGuardBandCells);
		const int64 DesiredWidth = FMath::RoundUpToPowerOfTwo(
			static_cast<uint64>(RequiredWidth + GuardCells * 2));
		const int64 DesiredHeight = FMath::RoundUpToPowerOfTwo(
			static_cast<uint64>(RequiredHeight + GuardCells * 2));

		const bool bCurrentLayoutCompatible = WorldMaskDimensions.X > 0
			&& WorldMaskDimensions.Y > 0
			&& WorldMaskCellSize.Equals(CellSize, UE_SMALL_NUMBER);
		// 只有网格分辨率一致才能沿用上一次的遮罩布局。
		if (bCurrentLayoutCompatible)
		{
			const int64 CurrentMinCellX = FMath::RoundToInt64((WorldMaskMin.X - GridOrigin.X) / CellSize.X);
			const int64 CurrentMinCellY = FMath::RoundToInt64((WorldMaskMin.Y - GridOrigin.Y) / CellSize.Y);
			const int64 InnerMaxCellX = CurrentMinCellX + WorldMaskDimensions.X - GuardCells;
			const int64 InnerMaxCellY = CurrentMinCellY + WorldMaskDimensions.Y - GuardCells;
			const bool bInsideGuardBand = RequiredMinCellX >= CurrentMinCellX + GuardCells
				&& RequiredMinCellY >= CurrentMinCellY + GuardCells
				&& RequiredMaxCellX <= InnerMaxCellX
				&& RequiredMaxCellY <= InnerMaxCellY;
			// 相机在预留边距内移动时维持同一套网格坐标。
			if (bInsideGuardBand)
			{
				return true;
			}
			Width = FMath::Max<int64>(WorldMaskDimensions.X, DesiredWidth);
			Height = FMath::Max<int64>(WorldMaskDimensions.Y, DesiredHeight);
		}
		else
		{
			Width = DesiredWidth;
			Height = DesiredHeight;
		}

		const int64 RequiredCenterCellX = (RequiredMinCellX + RequiredMaxCellX) / 2;
		const int64 RequiredCenterCellY = (RequiredMinCellY + RequiredMaxCellY) / 2;
		MinCellX = RequiredCenterCellX - Width / 2;
		MinCellY = RequiredCenterCellY - Height / 2;
	}

	// 逻辑遮罩受单边纹理尺寸及总格数预算限制。
	if (Width > MaxWorldMaskDimension || Height > MaxWorldMaskDimension
		|| Width * Height > MaxWorldMaskCells)
	{
		return false;
	}

	WorldMaskCellSize = CellSize;
	WorldMaskDimensions = FIntPoint(static_cast<int32>(Width), static_cast<int32>(Height));
	WorldMaskMin = GridOrigin + FVector2D(MinCellX * CellSize.X, MinCellY * CellSize.Y);
	WorldMaskSize = FVector2D(Width * CellSize.X, Height * CellSize.Y);
	return true;
}

void AMassBattleFrameFogOfWar::EnsureWorldVisibilityMask()
{
	const FIntPoint PreviousDimensions = WorldMaskDimensions;
	const FVector2D PreviousCellSize = WorldMaskCellSize;
	const FVector2D PreviousWorldMin = WorldMaskMin;
	const FVector2D PreviousWorldSize = WorldMaskSize;
	bWorldMaskLayoutValid = ResolveWorldMaskLayout();
	// 本帧没有可覆盖的地图区域时保留上一张可见性纹理。
	if (!bWorldMaskLayoutValid)
	{
		return;
	}

	// 一场对局共用一张遮罩，首次取得布局时创建。
	if (!WorldVisibilityMask)
	{
		WorldVisibilityMask = NewObject<UTextureRenderTarget2D>(this, TEXT("MassBattleFogWorldVisibilityMask"), RF_Transient);
	}

	const bool bNeedsInitialization = WorldVisibilityMask->SizeX != WorldMaskDimensions.X
		|| WorldVisibilityMask->SizeY != WorldMaskDimensions.Y
		|| PreviousDimensions != WorldMaskDimensions
		|| PreviousCellSize != WorldMaskCellSize;
	// 尺寸或网格比例改变后需要重新分配遮罩。
	if (bNeedsInitialization)
	{
		WorldVisibilityMask->ClearColor = FLinearColor::Black;
		WorldVisibilityMask->bForceLinearGamma = true;
		WorldVisibilityMask->AddressX = TA_Clamp;
		WorldVisibilityMask->AddressY = TA_Clamp;
		WorldVisibilityMask->Filter = TF_Nearest;
		// UE 5.8's UTextureRenderTarget2D whitelist uses PF_G8 for a single
		// 8-bit UNORM render-target channel (PF_R8 is buffer-only here).
		WorldVisibilityMask->InitCustomFormat(WorldMaskDimensions.X, WorldMaskDimensions.Y, PF_G8, false);
		WorldVisibilityMask->UpdateResourceImmediate(true);
	}

	const bool bWorldLayoutChanged = PreviousDimensions != WorldMaskDimensions
		|| PreviousCellSize != WorldMaskCellSize
		|| PreviousWorldMin != WorldMaskMin
		|| PreviousWorldSize != WorldMaskSize;
	bForceLogicMaskUpdate |= bNeedsInitialization || bWorldLayoutChanged;
}
