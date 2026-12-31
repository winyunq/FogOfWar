#pragma once

#include "CoreMinimal.h"

// 采集完成后只读。所有小地图控件和渲染线程共享这两组数据。
struct FMassBattleMinimapSnapshot
{
	// XYZ 为位置。W 打包阵营、受击、选中与常亮标志，视野提供者排在最前。
	TArray<FVector4f> Units;
	int32 VisionSourceCount = 0;
	// 暴露标记、常亮单位和记忆建筑只绘制图标，不写视野模板。
	TArray<FVector4f> FogVisibleMarkers;
};

using FMassBattleMinimapSnapshotRef = TSharedRef<const FMassBattleMinimapSnapshot, ESPMode::ThreadSafe>;
