#pragma once

#include "SceneViewExtension.h"
#include <atomic>

class FMassBattleUnitColorViewExtension final : public FWorldSceneViewExtension
{
public:
	using FWorldSceneViewExtension::FWorldSceneViewExtension;
	std::atomic_bool bHasSelection = false;

	virtual void PostRenderBasePassDeferred_RenderThread(
		FRDGBuilder& GraphBuilder, FSceneView& View, const FRenderTargetBindingSlots& Targets,
		TRDGUniformBufferRef<FSceneTextureUniformParameters> SceneTextures) override;

	virtual void SubscribeToPostProcessingPass(EPostProcessingPass Pass, const FSceneView& View,
		FAfterPassCallbackDelegateArray& Callbacks, bool bIsPassEnabled) override;

private:
	FScreenPassTexture DrawSelection_RenderThread(FRDGBuilder& GraphBuilder, const FSceneView& View,
		const FPostProcessMaterialInputs& Inputs);
};
