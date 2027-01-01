// Copyright Winyunq, 2025. All Rights Reserved.

#include "UI/MassBattleFrameMinimapWidget.h"

#include "Blueprint/WidgetTree.h"
#include "Components/BoxComponent.h"
#include "Components/Image.h"
#include "Engine/Texture2D.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "HAL/PlatformTime.h"
#include "Minimap/MapPackageProfilePaths.h"
#include "Minimap/MapRegion.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Paths.h"
#include "Subsystems/MassBattleFogRenderSubsystem.h"
#include "Subsystems/MassBattleSubsystem.h"
#include "MassBattleFogCadence.h"
#include "UI/MassBattleFrameMinimapSlate.h"

namespace
{
	constexpr float FallbackMapSizeUU = 65536.0f;
	constexpr int32 TeamIdLookupSize = 1 << 10;
	const TCHAR* MassBattleMinimapMapRegionSection = TEXT("MapRegion");
	const TCHAR* MinimapColorSection = TEXT("MinimapUnitColors");
	const TCHAR* MinimapBackgroundSection = TEXT("MinimapBackground");

	FString GetMapRegionPath(const UWorld* World)
	{
		return MassBattleMapProfilePaths::GetMapRegionIniPath(World);
	}

	FString GetMinimapColorPath(const UWorld* World)
	{
		return MassBattleMapProfilePaths::GetMinimapColorsIniPath(World);
	}

	FString GetMinimapBackgroundPath(const UWorld* World)
	{
		return MassBattleMapProfilePaths::GetMinimapBackgroundIniPath(World);
	}

	void ReadMinimapColor(const FConfigFile& IniFile, const TCHAR* Key, FLinearColor& InOutColor)
	{
		FString Value;
		FLinearColor ParsedColor;
		// 只有本地图提供了可解析的阵营颜色才覆盖默认色。
		if (IniFile.GetString(MinimapColorSection, Key, Value) && ParsedColor.InitFromString(Value))
		{
			InOutColor = ParsedColor;
		}
	}
}

UMassBattleFrameMinimapWidget::UMassBattleFrameMinimapWidget(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
}

// 组件面板分类只供 UMG 编辑器展示。
#if WITH_EDITOR
const FText UMassBattleFrameMinimapWidget::GetPaletteCategory()
{
	return NSLOCTEXT("FogOfWar", "MassBattleFrameMinimapPaletteCategory", "Fog of War");
}
#endif

TSharedRef<SWidget> UMassBattleFrameMinimapWidget::RebuildWidget()
{
	// 初始化与 Slate 重建共用同一份地图快照，先执行的一方创建它。
	if (!RenderData.IsValid())
	{
		RenderData = MakeShared<FMassBattleMinimapRenderData, ESPMode::ThreadSafe>();
	}
	return SAssignNew(RuntimeSlateWidget, SMassBattleFrameMinimap)
		.RenderData(RenderData);
}

void UMassBattleFrameMinimapWidget::ReleaseSlateResources(const bool bReleaseChildren)
{
	DisconnectMinimap();
	Super::ReleaseSlateResources(bReleaseChildren);
	RuntimeSlateWidget.Reset();
	// 渲染资源只在 Slate 控件存续期间挂接到场景。
	if (RenderData.IsValid())
	{
		RenderData->Release_GameThread();
		RenderData.Reset();
	}
}

void UMassBattleFrameMinimapWidget::NativeConstruct()
{
	Super::NativeConstruct();
	ApplyBaseMapTextureFromConfig();
	InitializeMassBattleFrameMinimap();
}

void UMassBattleFrameMinimapWidget::NativeDestruct()
{
	DisconnectMinimap();
	Super::NativeDestruct();
}

bool UMassBattleFrameMinimapWidget::InitializeMassBattleFrameMinimap()
{
	DisconnectMinimap();
	// 编辑器预览没有正在运行的战场，不订阅模拟帧。
	if (IsDesignTime() || !ResolveMapRegion())
	{
		return false;
	}
	// 初始化与 Slate 重建共用同一份地图快照，先执行的一方创建它。
	if (!RenderData.IsValid())
	{
		RenderData = MakeShared<FMassBattleMinimapRenderData, ESPMode::ThreadSafe>();
	}
	Filter = GetWorld()->GetSubsystem<UMassBattleFogRenderSubsystem>();
	Battle = GetWorld()->GetSubsystem<UMassBattleSubsystem>();
	Filter->OnMinimapSnapshotReady.AddUObject(this, &ThisClass::UploadSnapshot);
	Battle->MassBattleTick.AddUniqueDynamic(this, &ThisClass::HandleBattleFrame);
	bIsSuccessfullyInitialized = true;
	return PushMassBattleFrameMinimapFrame();
}

void UMassBattleFrameMinimapWidget::DisconnectMinimap()
{
	// UMG 也会在战场世界销毁之后释放 Slate 资源。
	if (Filter.IsValid()) Filter->OnMinimapSnapshotReady.RemoveAll(this);
	// 控件移除后不再为它采集单位。
	if (Battle.IsValid()) Battle->MassBattleTick.RemoveDynamic(this, &ThisClass::HandleBattleFrame);
	Filter.Reset();
	Battle.Reset();
	bIsSuccessfullyInitialized = false;
}

void UMassBattleFrameMinimapWidget::HandleBattleFrame(float StepSeconds, int32 Tick)
{
	// 更新率 0 仅响应显式刷新。自动刷新由逻辑帧产生，多个控件共享一次采集。
	if (UpdateRateHz > 0.0f && UE::FogOfWar::IsSampleFrame(Tick, StepSeconds, UpdateRateHz))
	{
		PushMassBattleFrameMinimapFrame();
	}
}

bool UMassBattleFrameMinimapWidget::PushMassBattleFrameMinimapFrame()
{
	// 蓝图在控件挂接前写入的参数由首次快照一起提交。
	if (!bIsSuccessfullyInitialized) return false;
	bSnapshotRequested = true;
	Filter->RequestMinimapSnapshotCollection();
	return true;
}

void UMassBattleFrameMinimapWidget::UploadSnapshot(FMassBattleMinimapSnapshotRef Snapshot)
{
	const UMassBattleFogRenderSubsystem* RenderFilter = Filter.Get();
	// 各小地图独立决定刷新频率，切换观察阵营或视野规则时所有地图必须同步换图。
	if (!bSnapshotRequested && DisplayedVisionRevision == RenderFilter->GetVisionRevision()) return;
	bSnapshotRequested = false;
	DisplayedVisionRevision = RenderFilter->GetVisionRevision();
	const double StartSeconds = FPlatformTime::Seconds();
	FMassBattleMinimapUploadData UploadData(MoveTemp(Snapshot));
	const bool bSceneFogActive = RenderFilter->IsConfiguredActive();
	// 小地图开雾半径跟随当前战场的视野配置。
	if (bSceneFogActive)
	{
		VisionRadiusUU = RenderFilter->GetVisionRadiusUU();
	}

	const FVector MapCenter3D = MapRegionTransform.GetLocation();
	const FVector2D MapMin(MapCenter3D.X - MapWorldSize.X * 0.5f, MapCenter3D.Y - MapWorldSize.Y * 0.5f);
	UploadData.MapMin = FVector2f(MapMin);
	UploadData.MapSize = FVector2f(MapWorldSize);
	UploadData.LogicalResolution = MinimapResolution;
	UploadData.VisionRadiusUU = VisionRadiusUU;
	UploadData.UnitRadiusUU = UnitRadiusUU;
	UploadData.UnitMarkerScale = UnitMarkerScale;
	UploadData.CombatUnitColor = CombatUnitColor;
	UploadData.NormalUnitColorLength = NormalUnitColorLength;
	UploadData.SelectedUnitColorLength = SelectedUnitColorLength;
	UploadData.bNormalizeTeamColorDirection = bNormalizeTeamColorDirection;
	// Minimap readability is independent from the stronger scene-fog treatment.
	// Both views still consume the same visibility state; only presentation opacity differs.
	UploadData.FogOpacity = FogDarkenOpacity;
	// Ownership of the compact snapshot moves to the render command. The render
	// thread uploads persistent buffers and performs all map projection/filtering.
	RenderData->Upload_GameThread(MoveTemp(UploadData));

	LastPerfStats.CpuAgentTraversalCount = 0;
	LastPerfStats.ParameterPushMs = static_cast<float>((FPlatformTime::Seconds() - StartSeconds) * 1000.0);
}

void UMassBattleFrameMinimapWidget::ApplyBaseMapTextureFromConfig()
{
	UWorld* World = GetWorld();
	// UMG 设计预览没有运行中的地图，沿用控件预览内容。
	if (!World)
	{
		return;
	}

	UWidgetTree* ParentTree = GetTypedOuter<UWidgetTree>();
	UUserWidget* ParentWidget = ParentTree
		? Cast<UUserWidget>(ParentTree->GetOuter())
		: nullptr;
	// 底图属于外层 HUD，独立预览不替换其底图资源。
	if (!ParentWidget || !ParentWidget->WidgetTree)
	{
		UE_LOG(LogTemp, Error,
			TEXT("MassBattle minimap: cannot resolve the owning widget tree for [%s]."),
			*MassBattleMapProfilePaths::GetCanonicalMapPackagePath(World));
		return;
	}

	UImage* BaseMapImage = ParentWidget->WidgetTree->FindWidget<UImage>(TEXT("ImageBaseMap"));
	// 只有提供底图槽的 HUD 才加载地图背景。
	if (!BaseMapImage)
	{
		UE_LOG(LogTemp, Error,
			TEXT("MassBattle minimap: owning widget has no ImageBaseMap for [%s]."),
			*MassBattleMapProfilePaths::GetCanonicalMapPackagePath(World));
		return;
	}

	// The designer brush is only a preview/default. Clear it before resolving the
	// exact-map profile so a map with no background never inherits another
	// theater's texture.
	BaseMapImage->SetBrushFromTexture(nullptr, false);

	const FString IniPath = GetMinimapBackgroundPath(World);
	// 未配置专用底图的地图使用 HUD 自带背景。
	if (!FPaths::FileExists(IniPath))
	{
		UE_LOG(LogTemp, Log,
			TEXT("MassBattle minimap: exact map [%s] has no background profile; background cleared. Expected [%s]."),
			*MassBattleMapProfilePaths::GetCanonicalMapPackagePath(World),
			*IniPath);
		return;
	}

	FConfigFile IniFile;
	IniFile.Read(IniPath);
	const FString CanonicalMapPath =
		MassBattleMapProfilePaths::GetCanonicalMapPackagePath(World);
	FString ProfileMapPath;
	// 禁止把另一张地图的地形底图套到当前地图。
	if (!IniFile.GetString(
			MinimapBackgroundSection,
			TEXT("MapPackagePath"),
			ProfileMapPath)
		|| !ProfileMapPath.Equals(CanonicalMapPath, ESearchCase::IgnoreCase))
	{
		UE_LOG(LogTemp, Error,
			TEXT("MassBattle minimap: profile [%s] does not declare exact map [%s]; refusing cross-map background fallback."),
			*IniPath,
			*CanonicalMapPath);
		return;
	}

	FString TexturePath;
	// 背景贴图是可选项，未指定时使用 HUD 画刷。
	if (!IniFile.GetString(
			MinimapBackgroundSection,
			TEXT("Texture"),
			TexturePath)
		|| TexturePath.IsEmpty())
	{
		return;
	}

	UTexture2D* BaseMapTexture = Cast<UTexture2D>(FSoftObjectPath(TexturePath).TryLoad());
	// 地图背景是独立资源，加载失败时保留原有画刷。
	if (!BaseMapTexture)
	{
		UE_LOG(LogTemp, Error,
			TEXT("MassBattle minimap: failed to load background texture [%s] for [%s]."),
			*TexturePath,
			*CanonicalMapPath);
		return;
	}

	BaseMapImage->SetBrushFromTexture(BaseMapTexture, false);
	UE_LOG(LogTemp, Log,
		TEXT("MassBattle minimap: bound exact map [%s] to background [%s]."),
		*CanonicalMapPath,
		*TexturePath);
}

void UMassBattleFrameMinimapWidget::LoadConfiguredTeamColors(TArray<FLinearColor>& OutTeamColors) const
{
	FConfigFile IniFile;
	const FString IniPath = GetMinimapColorPath(GetWorld());
	FLinearColor ConfiguredDefaultTeamColor = DefaultTeamColor;
	IniFile.Read(IniPath);
	ReadMinimapColor(IniFile, TEXT("DefaultTeamColor"), ConfiguredDefaultTeamColor);
	// Team IDs occupy ten bits. Unspecified slots inherit the profile colour.
	OutTeamColors.Init(ConfiguredDefaultTeamColor, TeamIdLookupSize);
	int32 TeamColorCount = TeamIdLookupSize;
	IniFile.GetInt(MinimapColorSection, TEXT("TeamColorCount"), TeamColorCount);
	const int32 End = FMath::Min(TeamColorCount, TeamIdLookupSize);
	for (int32 Index = 0; Index < End; ++Index)
	{
		ReadMinimapColor(IniFile, *FString::Printf(TEXT("TeamColor%d"), Index), OutTeamColors[Index]);
	}
}

void UMassBattleFrameMinimapWidget::SetUpdateRateHz(const float InUpdateRateHz)
{
	UpdateRateHz = FMath::Max(0.0f, InUpdateRateHz);
}

void UMassBattleFrameMinimapWidget::SetMinimapResolution(const int32 InResolution)
{
	MinimapResolution = FMath::Clamp(InResolution, 16, 2048);
	PushMassBattleFrameMinimapFrame();
}

void UMassBattleFrameMinimapWidget::SetFogDarkenOpacity(const float InOpacity)
{
	FogDarkenOpacity = FMath::Clamp(InOpacity, 0.0f, 1.0f);
	PushMassBattleFrameMinimapFrame();
}

void UMassBattleFrameMinimapWidget::SetVisionRadiusUU(const float InRadiusUU)
{
	VisionRadiusUU = FMath::Max(0.0f, InRadiusUU);
	PushMassBattleFrameMinimapFrame();
}

void UMassBattleFrameMinimapWidget::SetUnitRadiusUU(const float InRadiusUU)
{
	UnitRadiusUU = FMath::Max(0.0f, InRadiusUU);
	PushMassBattleFrameMinimapFrame();
}

void UMassBattleFrameMinimapWidget::SetUnitMarkerScale(float InScale)
{
	UnitMarkerScale = InScale;
	PushMassBattleFrameMinimapFrame();
}

void UMassBattleFrameMinimapWidget::CommitTeamColors(const TConstArrayView<FLinearColor> InTeamColors)
{
	// 场景与小地图共享十位阵营编号，颜色表必须覆盖整个编号域。
	if (InTeamColors.Num() != TeamIdLookupSize)
	{
		return;
	}
	// 渲染资源只在 Slate 控件存续期间挂接到场景。
	if (RenderData.IsValid())
	{
		BindMassBattleTeamColorsToScene(GetWorld() ? GetWorld()->Scene : nullptr, RenderData);
		RenderData->UploadTeamColors_GameThread(InTeamColors);
	}
}

bool UMassBattleFrameMinimapWidget::ResolveMapRegion()
{
	UWorld* World = GetWorld();
	// UMG 设计预览没有运行中的地图，沿用控件预览内容。
	if (!World)
	{
		return false;
	}

	for (TActorIterator<AMapRegion> It(World); It; ++It)
	{
		const AMapRegion* Region = *It;
		const FVector Extent = Region->RegionComponent->GetScaledBoxExtent();
		// 有覆盖面积的场景区域优先于地图配置中的范围。
		if (Extent.X > 0.0f && Extent.Y > 0.0f)
		{
			MapRegionTransform = Region->RegionComponent->GetComponentTransform();
			MapWorldSize = FVector2D(Extent.X * 2.0f, Extent.Y * 2.0f);
			return true;
		}
	}

	FConfigFile Config;
	Config.Read(GetMapRegionPath(World));
	float OriginX = -FallbackMapSizeUU * 0.5f;
	float OriginY = -FallbackMapSizeUU * 0.5f;
	float SizeX = FallbackMapSizeUU;
	float SizeY = FallbackMapSizeUU;
	Config.GetFloat(MassBattleMinimapMapRegionSection, TEXT("OriginX"), OriginX);
	Config.GetFloat(MassBattleMinimapMapRegionSection, TEXT("OriginY"), OriginY);
	Config.GetFloat(MassBattleMinimapMapRegionSection, TEXT("SizeX"), SizeX);
	Config.GetFloat(MassBattleMinimapMapRegionSection, TEXT("SizeY"), SizeY);

	MapRegionTransform = FTransform(FRotator::ZeroRotator, FVector(OriginX + SizeX * 0.5f, OriginY + SizeY * 0.5f, 0.0f));
	MapWorldSize = FVector2D(FMath::Max(1.0f, SizeX), FMath::Max(1.0f, SizeY));
	return true;
}
