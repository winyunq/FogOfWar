#pragma once

#include "CoreMinimal.h"
#include "UObject/SoftObjectPath.h"
#include "MassBattleAgentRendererKey.generated.h"

/** Each renderer class owns its mesh and animation data. Units can share a gameplay subtype across classes. */
USTRUCT()
struct FOGOFWAR_API FMassBattleAgentRendererKey
{
	GENERATED_BODY()

	UPROPERTY()
	int32 SubTypeIndex = INDEX_NONE;

	UPROPERTY()
	FSoftObjectPath RendererClass;

	FMassBattleAgentRendererKey() = default;
	FMassBattleAgentRendererKey(int32 InSubTypeIndex, const FSoftObjectPath& InRendererClass)
		: SubTypeIndex(InSubTypeIndex), RendererClass(InRendererClass) {}

	bool operator==(const FMassBattleAgentRendererKey& Other) const
	{
		return SubTypeIndex == Other.SubTypeIndex && RendererClass == Other.RendererClass;
	}

	friend uint32 GetTypeHash(const FMassBattleAgentRendererKey& Key)
	{
		return HashCombineFast(GetTypeHash(Key.SubTypeIndex), GetTypeHash(Key.RendererClass));
	}
};
