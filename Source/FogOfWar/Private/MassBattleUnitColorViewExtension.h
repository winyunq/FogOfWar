#pragma once

#include "SceneViewExtension.h"

class FMassBattleUnitColorViewExtension final : public FWorldSceneViewExtension
{
public:
	using FWorldSceneViewExtension::FWorldSceneViewExtension;

	virtual void PostRenderBasePassDeferred_RenderThread(
		FRDGBuilder& GraphBuilder, FSceneView& View, const FRenderTargetBindingSlots& Targets,
		TRDGUniformBufferRef<FSceneTextureUniformParameters> SceneTextures) override;
};
