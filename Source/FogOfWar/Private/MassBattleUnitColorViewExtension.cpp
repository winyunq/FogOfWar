#include "MassBattleUnitColorViewExtension.h"

#include "GlobalShader.h"
#include "PixelShaderUtils.h"
#include "PostProcess/PostProcessMaterialInputs.h"
#include "PostProcess/SceneRenderTargets.h"
#include "RenderGraphBuilder.h"
#include "RHIStaticStates.h"
#include "SceneRendering.h"
#include "SceneUniformBuffer.h"
#include "ShaderParameterStruct.h"

// Per view and per render graph. A second viewport must never pick up another
// player's outline, or a mask left over from the previous frame.
struct FMassBattleSelectionMasks
{
	TMap<const FSceneView*, FRDGTextureRef> Views;
};
RDG_REGISTER_BLACKBOARD_STRUCT(FMassBattleSelectionMasks)

class FMassBattleSelectionMaskPS final : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FMassBattleSelectionMaskPS);
	SHADER_USE_PARAMETER_STRUCT(FMassBattleSelectionMaskPS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, UnitAttributes)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()
};

class FMassBattleSelectionOutlinePS final : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FMassBattleSelectionOutlinePS);
	SHADER_USE_PARAMETER_STRUCT(FMassBattleSelectionOutlinePS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FSceneUniformParameters, Scene)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<uint>, SelectionMask)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D, UnitDepth)
		SHADER_PARAMETER(FVector4f, PixelToMask)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()
};

IMPLEMENT_GLOBAL_SHADER(FMassBattleSelectionMaskPS, "/Plugin/FogOfWar/Private/MassBattleUnitColor.usf", "SelectionMaskPS", SF_Pixel);
IMPLEMENT_GLOBAL_SHADER(FMassBattleSelectionOutlinePS, "/Plugin/FogOfWar/Private/MassBattleUnitColor.usf", "SelectionOutlinePS", SF_Pixel);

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

	if (bHasSelection.load(std::memory_order_relaxed))
	{
		// Unit lighting below replaces GBufferB. Extract the selected team first,
		// using the same depth-tested unit stencil as the colour pass.
		const FRDGTextureDesc MaskDesc = FRDGTextureDesc::Create2D(Textures.GBufferB->Desc.Extent,
			PF_R16_UINT, FClearValueBinding::Black, TexCreate_RenderTargetable | TexCreate_ShaderResource);
		FRDGTextureRef Mask = GraphBuilder.CreateTexture(MaskDesc, TEXT("MassBattle.SelectedTeam"));
		GraphBuilder.Blackboard.GetOrCreate<FMassBattleSelectionMasks>().Views.Add(&View, Mask);
		auto* MaskParameters = GraphBuilder.AllocParameters<FMassBattleSelectionMaskPS::FParameters>();
		MaskParameters->UnitAttributes = Textures.GBufferB;
		MaskParameters->RenderTargets[0] = FRenderTargetBinding(Mask, ERenderTargetLoadAction::EClear);
		MaskParameters->RenderTargets.DepthStencil = Parameters->RenderTargets.DepthStencil;
		TShaderMapRef<FMassBattleSelectionMaskPS> MaskShader(ShaderMap);
		FPixelShaderUtils::AddFullscreenPass(GraphBuilder, ShaderMap, RDG_EVENT_NAME("MassBattleSelectedTeam"),
			MaskShader, MaskParameters, Info.ViewRect, nullptr, nullptr, Stencil, UnitMask);
	}

	TShaderMapRef<FMassBattleUnitColorPS> PixelShader(ShaderMap);
	FPixelShaderUtils::AddFullscreenPass(GraphBuilder, ShaderMap, RDG_EVENT_NAME("MassBattleUnitColor"),
		PixelShader, Parameters, Info.ViewRect, Blend, nullptr, Stencil, UnitMask);
}

void FMassBattleUnitColorViewExtension::SubscribeToPostProcessingPass(EPostProcessingPass Pass,
	const FSceneView& View, FAfterPassCallbackDelegateArray& Callbacks, bool bIsPassEnabled)
{
	if (Pass == EPostProcessingPass::Tonemap && bIsPassEnabled)
	{
		Callbacks.Add(FAfterPassCallbackDelegate::CreateRaw(this, &FMassBattleUnitColorViewExtension::DrawSelection_RenderThread));
	}
}

FScreenPassTexture FMassBattleUnitColorViewExtension::DrawSelection_RenderThread(
	FRDGBuilder& GraphBuilder, const FSceneView& View, const FPostProcessMaterialInputs& Inputs)
{
	// Draw into the existing post-tonemap colour target. Selection never
	// contributes to exposure, bloom, or hit flashes.
	FScreenPassTexture Output = Inputs.ReturnUntouchedSceneColorForPostProcessing(GraphBuilder);
	const auto* Masks = GraphBuilder.Blackboard.Get<FMassBattleSelectionMasks>();
	FRDGTextureRef Mask = Masks ? Masks->Views.FindRef(&View) : nullptr;
	if (!Mask) return Output;

	const FViewInfo& Info = static_cast<const FViewInfo&>(View);
	const FVector2f Scale = FVector2f(Info.ViewRect.Size()) / FVector2f(Output.ViewRect.Size());
	const FVector2f Offset = FVector2f(Info.ViewRect.Min) - FVector2f(Output.ViewRect.Min) * Scale;
	auto* Parameters = GraphBuilder.AllocParameters<FMassBattleSelectionOutlinePS::FParameters>();
	Parameters->Scene = Info.GetSceneUniforms().GetBuffer(GraphBuilder);
	Parameters->SelectionMask = Mask;
	Parameters->UnitDepth = Info.GetSceneTextures().Depth.Resolve;
	Parameters->PixelToMask = FVector4f(Scale.X, Scale.Y, Offset.X, Offset.Y);
	Parameters->RenderTargets[0] = FRenderTargetBinding(Output.Texture, ERenderTargetLoadAction::ELoad);
	const FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(View.GetFeatureLevel());
	TShaderMapRef<FMassBattleSelectionOutlinePS> OutlineShader(ShaderMap);
	auto* Blend = TStaticBlendState<CW_RGB, BO_Add, BF_SourceAlpha, BF_InverseSourceAlpha>::GetRHI();
	FPixelShaderUtils::AddFullscreenPass(GraphBuilder, ShaderMap, RDG_EVENT_NAME("MassBattleSelectionOutline"),
		OutlineShader, Parameters, Output.ViewRect, Blend);
	return Output;
}
