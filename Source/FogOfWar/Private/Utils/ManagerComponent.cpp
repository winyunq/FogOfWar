// Copyright 2024 zhmyh1337 (https://github.com/zhmyh1337/). All Rights Reserved.


#include "Utils/ManagerComponent.h"

DEFINE_LOG_CATEGORY(LogManagerComponent);

void UManagerComponent::Register(TSubclassOf<UObject> Class, UObject* Object)
{
	// 蓝图的注册操作需要同时指定服务类型和实例，空槽位不占用注册名额。
	if (!Class || !Object)
	{
		return;
	}

	// 每种服务只接受首个实例，后续注册不能替换已交付的对象。
	if (RegisteredMap.Contains(Class))
	{
		UE_LOG(LogManagerComponent, Log, TEXT("Class %s is already registered with the %s."), *Class->GetName(), *GetName());
		return;
	}

	RegisteredMap.Add(Class, Object);

	TArray<FObjectRegisteredInManager> Callbacks;
	RegistrationCallbacks.RemoveAndCopyValue(Class, Callbacks);
	for (const FObjectRegisteredInManager& Callback : Callbacks)
	{
		Callback.ExecuteIfBound(Object);
	}
}

UObject* UManagerComponent::Resolve(TSubclassOf<UObject> Class) const
{
	return RegisteredMap.FindRef(Class);
}

void UManagerComponent::WaitForRegistrationAsync(TSubclassOf<UObject> Class, const FObjectRegisteredInManager& Callback)
{
	// 服务已就绪时立即交付，其他订阅等待首次注册。
	if (UObject* Object = Resolve(Class))
	{
		Callback.ExecuteIfBound(Object);
		return;
	}

	RegistrationCallbacks.FindOrAdd(Class).Add(Callback);
}
