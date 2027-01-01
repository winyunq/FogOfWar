#include "MassBattleUnitColorViewExtension.h"

#include "GlobalShader.h"
#include "PixelShaderUtils.h"
#include "PostProcess/SceneRenderTargets.h"
#include "RenderGraphBuilder.h"
#include "RHIStaticStates.h"
#include "SceneRendering.h"
#include "ShaderParameterStruct.h"

class FMassBattleUnitColorPS final : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FMassBattleUnitColorPS);
	SHADER_USE_PARAMETER_STRUCT(FMassBattleUnitColorPS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, UnitBaseColor)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()
};

IMPLEMENT_GLOBAL_SHADER(FMassBattleUnitColorPS, "/Plugin/FogOfWar/Private/MassBattleUnitColor.usf", "MainPS", SF_Pixel);

void FMassBattleUnitColorViewExtension::PostRenderBasePassDeferred_RenderThread(
	FRDGBuilder& GraphBuilder, FSceneView& View, const FRenderTargetBindingSlots& Targets,
	TRDGUniformBufferRef<FSceneTextureUniformParameters>)
{
	const FViewInfo& Info = static_cast<const FViewInfo&>(View);
	const FSceneTextures& Textures = Info.GetSceneTextures();
	if (!Info.bUsesLightingChannels || !View.Family->EngineShowFlags.Lighting || !Textures.GBufferC)
	{
		return;
	}

	auto* Parameters = GraphBuilder.AllocParameters<FMassBattleUnitColorPS::FParameters>();
	Parameters->View = View.ViewUniformBuffer;
	Parameters->UnitBaseColor = Textures.GBufferC;
	Parameters->RenderTargets[0] = FRenderTargetBinding(Targets[0].GetTexture(), ERenderTargetLoadAction::ELoad);
	Parameters->RenderTargets[1] = FRenderTargetBinding(Textures.GBufferB, ERenderTargetLoadAction::ELoad);
	Parameters->RenderTargets.DepthStencil = FDepthStencilBinding(Targets.DepthStencil.GetTexture(),
		ERenderTargetLoadAction::ELoad, ERenderTargetLoadAction::ELoad, FExclusiveDepthStencil::DepthRead_StencilRead);

	// Add to existing emissive (including unlit health bars), replace only the material lighting data.
	auto* Blend = TStaticBlendState<CW_RGB, BO_Add, BF_One, BF_One, BO_Add, BF_One, BF_Zero, CW_RGBA>::GetRHI();
	constexpr uint8 UnitMask = STENCIL_LIGHTING_CHANNELS_MASK(1 << 2);
	auto* Stencil = TStaticDepthStencilState<false, CF_Always,
		true, CF_Equal, SO_Keep, SO_Keep, SO_Keep, false, CF_Always, SO_Keep, SO_Keep, SO_Keep, UnitMask, 0>::GetRHI();
	const FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(View.GetFeatureLevel());
	TShaderMapRef<FMassBattleUnitColorPS> PixelShader(ShaderMap);
	FPixelShaderUtils::AddFullscreenPass(GraphBuilder, ShaderMap, RDG_EVENT_NAME("MassBattleUnitColor"),
		PixelShader, Parameters, Info.ViewRect, Blend, nullptr, Stencil, UnitMask);
}
