// Copyright Winyunq, 2025. All Rights Reserved.
// Commercial extension: see COMMERCIAL_FEATURE_LICENSE.md.

#include "MassBattleFrameFogSceneViewExtension.h"

#include "CommonRenderResources.h"
#include "Engine/TextureRenderTarget.h"
#include "GlobalShader.h"
#include "MassBattleFogUpload.h"
#include "Async/Async.h"
#include "PipelineStateCache.h"
#include "PostProcess/PostProcessMaterialInputs.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderTargetPool.h"
#include "RHICommandList.h"
#include "RHIGPUReadback.h"
#include "RHIStaticStates.h"
#include "SceneView.h"
#include "ShaderParameterStruct.h"

DEFINE_LOG_CATEGORY_STATIC(LogMassBattleFrameFogScene, Log, All);
DECLARE_GPU_STAT_NAMED(MassBattleFrameFogComposite, TEXT("MassBattleFrameFog Composite"));
DECLARE_GPU_STAT_NAMED(MassBattleFrameFogSceneVisualMask, TEXT("MassBattleFrameFog Scene Visual Mask"));
DECLARE_GPU_STAT_NAMED(MassBattleFrameFogLogicMask, TEXT("MassBattleFrameFog Logic Mask"));

namespace
{
	class FMassBattleFrameFogVisionVS final : public FGlobalShader
	{
	public:
		DECLARE_GLOBAL_SHADER(FMassBattleFrameFogVisionVS);
		SHADER_USE_PARAMETER_STRUCT(FMassBattleFrameFogVisionVS, FGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
			SHADER_PARAMETER(float, VisionRadiusUU)
			SHADER_PARAMETER(float, VisionPredictionSeconds)
			SHADER_PARAMETER(float, SceneProjectionPlaneZ)
			SHADER_PARAMETER_SRV(Buffer<float>, VisionSourcePositions)
		END_SHADER_PARAMETER_STRUCT()
	};

	class FMassBattleFrameFogVisionPS final : public FGlobalShader
	{
	public:
		DECLARE_GLOBAL_SHADER(FMassBattleFrameFogVisionPS);
		SHADER_USE_PARAMETER_STRUCT(FMassBattleFrameFogVisionPS, FGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER(float, VisibilityStateValue)
		END_SHADER_PARAMETER_STRUCT()
	};

	class FMassBattleFrameFogWorldMaskVS final : public FGlobalShader
	{
	public:
		DECLARE_GLOBAL_SHADER(FMassBattleFrameFogWorldMaskVS);
		SHADER_USE_PARAMETER_STRUCT(FMassBattleFrameFogWorldMaskVS, FGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER(FVector2f, WorldMaskMin)
			SHADER_PARAMETER(FVector2f, WorldMaskSize)
			SHADER_PARAMETER(float, VisionRadiusUU)
			SHADER_PARAMETER(float, VisionPredictionSeconds)
			SHADER_PARAMETER_SRV(Buffer<float>, VisionSourcePositions)
		END_SHADER_PARAMETER_STRUCT()
	};

	class FMassBattleFrameFogWorldMaskPS final : public FGlobalShader
	{
	public:
		DECLARE_GLOBAL_SHADER(FMassBattleFrameFogWorldMaskPS);
		SHADER_USE_PARAMETER_STRUCT(FMassBattleFrameFogWorldMaskPS, FGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER(float, VisibilityStateValue)
		END_SHADER_PARAMETER_STRUCT()
	};

	class FMassBattleFrameFogCompositeVS final : public FGlobalShader
	{
	public:
		DECLARE_GLOBAL_SHADER(FMassBattleFrameFogCompositeVS);
		SHADER_USE_PARAMETER_STRUCT(FMassBattleFrameFogCompositeVS, FGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER(FVector2f, InputExtent)
			SHADER_PARAMETER(FVector2f, InputViewRectMin)
			SHADER_PARAMETER(FVector2f, InputViewRectSize)
		END_SHADER_PARAMETER_STRUCT()
	};

	class FMassBattleFrameFogCompositePS final : public FGlobalShader
	{
	public:
		DECLARE_GLOBAL_SHADER(FMassBattleFrameFogCompositePS);
		SHADER_USE_PARAMETER_STRUCT(FMassBattleFrameFogCompositePS, FGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER(float, FogOpacity)
			SHADER_PARAMETER(FVector4f, FogColorGrade)
			SHADER_PARAMETER(uint32, Debug)
			SHADER_PARAMETER_RDG_TEXTURE(Texture2D, SceneColor)
			SHADER_PARAMETER_RDG_TEXTURE(Texture2D, VisibilityMask)
			SHADER_PARAMETER_SAMPLER(SamplerState, LinearSampler)
		END_SHADER_PARAMETER_STRUCT()
	};

	IMPLEMENT_GLOBAL_SHADER(FMassBattleFrameFogVisionVS, "/Plugin/FogOfWar/Private/MassBattleFrameFogScene.usf", "VisionVS", SF_Vertex);
	IMPLEMENT_GLOBAL_SHADER(FMassBattleFrameFogVisionPS, "/Plugin/FogOfWar/Private/MassBattleFrameFogScene.usf", "VisionPS", SF_Pixel);
	IMPLEMENT_GLOBAL_SHADER(FMassBattleFrameFogWorldMaskVS, "/Plugin/FogOfWar/Private/MassBattleFrameFogScene.usf", "WorldMaskVS", SF_Vertex);
	IMPLEMENT_GLOBAL_SHADER(FMassBattleFrameFogWorldMaskPS, "/Plugin/FogOfWar/Private/MassBattleFrameFogScene.usf", "WorldMaskPS", SF_Pixel);
	IMPLEMENT_GLOBAL_SHADER(FMassBattleFrameFogCompositeVS, "/Plugin/FogOfWar/Private/MassBattleFrameFogScene.usf", "CompositeVS", SF_Vertex);
	IMPLEMENT_GLOBAL_SHADER(FMassBattleFrameFogCompositePS, "/Plugin/FogOfWar/Private/MassBattleFrameFogScene.usf", "CompositePS", SF_Pixel);

	BEGIN_SHADER_PARAMETER_STRUCT(FVisionPassParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FMassBattleFrameFogVisionVS::FParameters, VSParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(FMassBattleFrameFogVisionPS::FParameters, PSParameters)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	BEGIN_SHADER_PARAMETER_STRUCT(FWorldMaskPassParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FMassBattleFrameFogWorldMaskVS::FParameters, VSParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(FMassBattleFrameFogWorldMaskPS::FParameters, PSParameters)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	BEGIN_SHADER_PARAMETER_STRUCT(FCompositePassParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FMassBattleFrameFogCompositeVS::FParameters, VSParameters)
		SHADER_PARAMETER_STRUCT_INCLUDE(FMassBattleFrameFogCompositePS::FParameters, PSParameters)
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	void ConfigurePipeline(
		FRHICommandList& RHICmdList,
		FGraphicsPipelineStateInitializer& PSO,
		FRHIVertexShader* VertexShader,
		FRHIPixelShader* PixelShader)
	{
		RHICmdList.ApplyCachedRenderTargets(PSO);
		PSO.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
		PSO.BoundShaderState.VertexDeclarationRHI = GEmptyVertexDeclaration.VertexDeclarationRHI;
		PSO.BoundShaderState.VertexShaderRHI = VertexShader;
		PSO.BoundShaderState.PixelShaderRHI = PixelShader;
		PSO.PrimitiveType = PT_TriangleList;
	}
}

FMassBattleFrameFogSceneViewExtension::FMassBattleFrameFogSceneViewExtension(const FAutoRegister& AutoRegister)
	: FSceneViewExtensionBase(AutoRegister)
{
}

FMassBattleFrameFogSceneViewExtension::~FMassBattleFrameFogSceneViewExtension() = default;

void FMassBattleFrameFogSceneViewExtension::Upload_GameThread(FMassBattleFrameFogSceneUploadData&& UploadData)
{
	bEnabled_GameThread = UploadData.bEnabled;
	TSharedRef<FMassBattleFrameFogSceneViewExtension, ESPMode::ThreadSafe> Self =
		StaticCastSharedRef<FMassBattleFrameFogSceneViewExtension>(FSceneViewExtensionBase::AsShared());
	ENQUEUE_RENDER_COMMAND(FUploadMassBattleFrameFogSceneData)(
		[Self, Data = MoveTemp(UploadData)](FRHICommandListImmediate& RHICmdList) mutable
		{
			Self->Upload_RenderThread(RHICmdList, Data);
		});
}

void FMassBattleFrameFogSceneViewExtension::Release_GameThread()
{
	bEnabled_GameThread = false;
	TSharedRef<FMassBattleFrameFogSceneViewExtension, ESPMode::ThreadSafe> Self =
		StaticCastSharedRef<FMassBattleFrameFogSceneViewExtension>(FSceneViewExtensionBase::AsShared());
	ENQUEUE_RENDER_COMMAND(FReleaseMassBattleFrameFogSceneData)(
		[Self](FRHICommandListImmediate& RHICmdList)
		{
			Self->Release_RenderThread();
		});
}

void FMassBattleFrameFogSceneViewExtension::ResolvePendingReadback_RenderThread()
{
	// 同一帧完成的多次提交仅交付最新的可见性图。未完成的拷贝继续留在 GPU 队列中。
	int32 Ready = 0;
	while (Ready < PendingCopies.Num() && PendingCopies[Ready].Texture->IsReady()) ++Ready;
	// 没有新图时继续显示上次的结果，渲染线程不阻塞等待。
	if (!Ready) return;

	auto& Copy = PendingCopies[Ready - 1];
	int32 RowPitch = 0;
	int32 BufferHeight = 0;
	const uint8* Source = static_cast<const uint8*>(Copy.Texture->Lock(RowPitch, &BufferHeight));
	const int32 Width = Copy.Dimensions.X;
	const int32 Height = Copy.Dimensions.Y;
	TArray<uint8> Cells;
	Cells.SetNumUninitialized(Width * Height);
	for (int32 Y = 0; Y < Height; ++Y)
	{
		FMemory::Memcpy(Cells.GetData() + Y * Width, Source + Y * RowPitch, Width);
	}
	Copy.Texture->Unlock();
	AsyncTask(ENamedThreads::GameThread, [OnReady = MoveTemp(Copy.OnReady), Cells = MoveTemp(Cells)]() mutable
	{
		OnReady(MoveTemp(Cells));
	});
	PendingCopies.RemoveAt(0, Ready, EAllowShrinking::No);
}

void FMassBattleFrameFogSceneViewExtension::Upload_RenderThread(
	FRHICommandListImmediate& RHICmdList,
	FMassBattleFrameFogSceneUploadData& UploadData)
{
	static_assert(sizeof(FVector4f) == sizeof(float) * 4, "Unexpected FVector4f storage.");

	ResolvePendingReadback_RenderThread();

	SourceCount_RenderThread = static_cast<uint32>(UploadData.VisionSourceSamples.Num());
	MassBattleFog::Upload<float>(
		RHICmdList,
		VisionSourcePositionBuffer,
		TEXT("MassBattleFrameFog.VisionSourcePositions"),
		PF_R32_FLOAT,
		UploadData.VisionSourceSamples);

	VisionRadiusUU_RenderThread = FMath::Max(0.0f, UploadData.VisionRadiusUU);
	VisionPredictionSeconds_RenderThread = FMath::Clamp(
		static_cast<float>(UploadData.UploadWorldTimeSeconds - UploadData.SourceSampleWorldTimeSeconds),
		0.0f,
		FMath::Max(0.0f, UploadData.MaxSourcePredictionSeconds));
	FogOpacity_RenderThread = FMath::Clamp(UploadData.FogOpacity, 0.0f, 1.0f);
	FogColorGrade_RenderThread = UploadData.FogColorGrade;
	SceneProjectionPlaneZ_RenderThread = UploadData.SceneProjectionPlaneZ;
	bEnabled_RenderThread = UploadData.bEnabled;
	bDebug_RenderThread = UploadData.bDebug;
	bDebugRevealAll_RenderThread = UploadData.bDebugRevealAll;

	// 场景显示和逻辑视野各有刷新频率，纯显示帧不生成逻辑遮罩。
	if (!UploadData.WorldMaskResource) return;
	const FTextureRHIRef LogicMaskTextureRHI = UploadData.WorldMaskResource->GetRenderTargetTexture();
	FRDGBuilder GraphBuilder(RHICmdList);
	const bool bCanDrawVisionSources = SourceCount_RenderThread > 0;
	TShaderMapRef<FMassBattleFrameFogWorldMaskVS> MaskVertexShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
	TShaderMapRef<FMassBattleFrameFogWorldMaskPS> MaskPixelShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));

	auto AddMaskRasterPass = [&] (
		FRDGTextureRef TargetTexture,
		const FIntPoint& TargetDimensions,
		const float RadiusUU,
		const float VisibilityValue,
		const TCHAR* PassLabel)
	{
		// 全图可见模式直接把逻辑遮罩填白。
		if (UploadData.bDebugRevealAll)
		{
			AddClearRenderTargetPass(GraphBuilder, TargetTexture, FLinearColor::White);
			return;
		}

		AddClearRenderTargetPass(GraphBuilder, TargetTexture, FLinearColor::Black);
		// 没有友军视野源时，保留刚清空的全黑遮罩。
		if (!bCanDrawVisionSources)
		{
			return;
		}

		FWorldMaskPassParameters* MaskPass = GraphBuilder.AllocParameters<FWorldMaskPassParameters>();
		MaskPass->RenderTargets[0] = FRenderTargetBinding(TargetTexture, ERenderTargetLoadAction::ELoad);
		FMassBattleFrameFogWorldMaskVS::FParameters MaskVS;
		MaskVS.WorldMaskMin = FVector2f(UploadData.WorldMaskMin);
		MaskVS.WorldMaskSize = FVector2f(UploadData.WorldMaskSize);
		MaskVS.VisionRadiusUU = RadiusUU;
		MaskVS.VisionPredictionSeconds = VisionPredictionSeconds_RenderThread;
		MaskVS.VisionSourcePositions = VisionSourcePositionBuffer.SRV;
		MaskPass->VSParameters = MaskVS;
		FMassBattleFrameFogWorldMaskPS::FParameters MaskPS;
		MaskPS.VisibilityStateValue = VisibilityValue;
		MaskPass->PSParameters = MaskPS;
		const uint32 InstanceCount = SourceCount_RenderThread;
		GraphBuilder.AddPass(
			RDG_EVENT_NAME("MassBattleFrameFog.%s(%u)", PassLabel, InstanceCount),
			MaskPass,
			ERDGPassFlags::Raster,
			[MaskPass, MaskVertexShader, MaskPixelShader, TargetDimensions, InstanceCount](FRDGAsyncTask, FRHICommandList& PassRHICmdList)
			{
				FGraphicsPipelineStateInitializer PSO;
				ConfigurePipeline(PassRHICmdList, PSO, MaskVertexShader.GetVertexShader(), MaskPixelShader.GetPixelShader());
				// Every surviving circle fragment writes the same binary value.
				// Last-writer-wins is the required OR, so blending only adds an
				// unnecessary render-target read/modify/write.
				PSO.BlendState = TStaticBlendState<CW_RED>::GetRHI();
				PSO.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
				SetGraphicsPipelineState(PassRHICmdList, PSO, 0);
				SetShaderParameters(PassRHICmdList, MaskVertexShader, MaskVertexShader.GetVertexShader(), MaskPass->VSParameters);
				SetShaderParameters(PassRHICmdList, MaskPixelShader, MaskPixelShader.GetPixelShader(), MaskPass->PSParameters);
				PassRHICmdList.SetViewport(0, 0, 0.0f, TargetDimensions.X, TargetDimensions.Y, 1.0f);
				PassRHICmdList.SetScissorRect(true, 0, 0, TargetDimensions.X, TargetDimensions.Y);
				PassRHICmdList.SetStreamSource(0, nullptr, 0);
				PassRHICmdList.DrawPrimitive(0, 2, InstanceCount);
				PassRHICmdList.SetScissorRect(false, 0, 0, 0, 0);
			});
	};

	FRDGTextureRef LogicMaskTexture = GraphBuilder.RegisterExternalTexture(
		CreateRenderTarget(LogicMaskTextureRHI, TEXT("MassBattleFrameFog.LogicVisibilityMask")));
	{
		// This function owns and executes a local graph. End the breadcrumb/event
		// scope before Execute(); RDG requires the current breadcrumb to have
		// returned to its sentinel when graph execution begins.
		RDG_EVENT_SCOPE_STAT(
			GraphBuilder,
			MassBattleFrameFogLogicMask,
			"MassBattleFrameFog LogicMask");
		AddMaskRasterPass(
			LogicMaskTexture,
			UploadData.WorldMaskDimensions,
			VisionRadiusUU_RenderThread,
			3.0f / 255.0f,
			TEXT("LogicCircles"));
	}

	// 相机或阵营改变时，上一张图还在 GPU 中也必须保留这次提交。
	FMaskCopy& Copy = PendingCopies.AddDefaulted_GetRef();
	Copy.Texture = MakeUnique<FRHIGPUTextureReadback>(TEXT("MassBattleFrameFog.VisibilityStateReadback"));
	Copy.Dimensions = UploadData.WorldMaskDimensions;
	Copy.OnReady = MoveTemp(UploadData.OnMaskReady);
	AddEnqueueCopyPass(GraphBuilder, Copy.Texture.Get(), LogicMaskTexture,
		FResolveRect(0, 0, Copy.Dimensions.X, Copy.Dimensions.Y));
	GraphBuilder.Execute();
}

void FMassBattleFrameFogSceneViewExtension::Release_RenderThread()
{
	VisionSourcePositionBuffer.Release();
	PendingCopies.Reset();
	SourceCount_RenderThread = 0;
	bEnabled_RenderThread = false;
}

void FMassBattleFrameFogSceneViewExtension::SubscribeToPostProcessingPass(
	const EPostProcessingPass Pass,
	const FSceneView& View,
	FAfterPassCallbackDelegateArray& InOutPassCallbacks,
	const bool bIsPassEnabled)
{
	// 迷雾在色调映射之后合成，每个视图只挂接一次。
	if (Pass == EPostProcessingPass::Tonemap && bIsPassEnabled)
	{
		InOutPassCallbacks.Add(FAfterPassCallbackDelegate::CreateRaw(
			this,
			&FMassBattleFrameFogSceneViewExtension::PostProcessPass_RenderThread));
	}
}

bool FMassBattleFrameFogSceneViewExtension::IsActiveThisFrame_Internal(const FSceneViewExtensionContext& Context) const
{
	return bEnabled_GameThread;
}

FScreenPassTexture FMassBattleFrameFogSceneViewExtension::PostProcessPass_RenderThread(
	FRDGBuilder& GraphBuilder,
	const FSceneView& View,
	const FPostProcessMaterialInputs& Inputs)
{
	// 暂停后没有下一次逻辑上传，最后一次读回由视图渲染完成。
	ResolvePendingReadback_RenderThread();
	const FScreenPassTextureSlice SceneColorSlice = Inputs.GetInput(EPostProcessMaterialInput::SceneColor);
	// 未输出场景颜色的视图不参与迷雾合成。
	if (!SceneColorSlice.IsValid())
	{
		return FScreenPassTexture();
	}
	// 关闭迷雾或全图可见时原样输出场景，省去整屏合成。
	if (!bEnabled_RenderThread || bDebugRevealAll_RenderThread)
	{
		return Inputs.ReturnUntouchedSceneColorForPostProcessing(GraphBuilder);
	}

	// A post-process input can be an array slice (for example in stereo/TSR).
	// CopyFromSlice is a no-copy conversion for an ordinary Texture2D and the
	// required safe copy for every other case.
	const FScreenPassTexture SceneColor = FScreenPassTexture::CopyFromSlice(
		GraphBuilder,
		SceneColorSlice);
	FScreenPassRenderTarget Output = Inputs.OverrideOutput;
	// 后处理链可以指定输出目标，其余视图按场景尺寸创建合成目标。
	if (!Output.IsValid())
	{
		Output = FScreenPassRenderTarget::CreateFromInput(
			GraphBuilder,
			SceneColor,
			View.GetOverwriteLoadAction(),
			TEXT("MassBattleFrameFog.SceneColor"));
	}

	const FIntPoint Extent = SceneColor.Texture->Desc.Extent;
	FRDGTextureDesc MaskDesc = FRDGTextureDesc::Create2D(
		Extent,
		PF_G8,
		FClearValueBinding::Black,
		TexCreate_RenderTargetable | TexCreate_ShaderResource);
	FRDGTextureRef VisibilityMask = GraphBuilder.CreateTexture(MaskDesc, TEXT("MassBattleFrameFog.VisibilityMask"));

	const FIntRect InputViewRect = SceneColor.ViewRect;
	const FIntRect OutputViewRect = Output.ViewRect;
	const bool bCanDrawVision = SourceCount_RenderThread > 0;
	// 友军提供的视野在屏幕遮罩上开窗，空场景保留黑色遮罩。
	if (bCanDrawVision)
	{
		FVisionPassParameters* VisionPass = GraphBuilder.AllocParameters<FVisionPassParameters>();
		VisionPass->RenderTargets[0] = FRenderTargetBinding(VisibilityMask, ERenderTargetLoadAction::EClear);
		FMassBattleFrameFogVisionVS::FParameters VisionVS;
		VisionVS.View = View.ViewUniformBuffer;
		VisionVS.VisionRadiusUU = VisionRadiusUU_RenderThread;
		VisionVS.VisionPredictionSeconds = VisionPredictionSeconds_RenderThread;
		VisionVS.SceneProjectionPlaneZ = SceneProjectionPlaneZ_RenderThread;
		VisionVS.VisionSourcePositions = VisionSourcePositionBuffer.SRV;
		VisionPass->VSParameters = VisionVS;
		FMassBattleFrameFogVisionPS::FParameters VisionPS;
		VisionPS.VisibilityStateValue = 1.0f;
		VisionPass->PSParameters = VisionPS;

		TShaderMapRef<FMassBattleFrameFogVisionVS> VertexShader(GetGlobalShaderMap(View.GetFeatureLevel()));
		TShaderMapRef<FMassBattleFrameFogVisionPS> PixelShader(GetGlobalShaderMap(View.GetFeatureLevel()));
		RDG_EVENT_SCOPE_STAT(
			GraphBuilder,
			MassBattleFrameFogSceneVisualMask,
			"MassBattleFrameFog Scene Visual Circles");
		const uint32 InstanceCount = SourceCount_RenderThread;
		GraphBuilder.AddPass(
			RDG_EVENT_NAME("MassBattleFrameFog.SceneVisualCircles(%u)", InstanceCount),
			VisionPass,
			ERDGPassFlags::Raster,
			[VisionPass, VertexShader, PixelShader, InputViewRect, InstanceCount](FRDGAsyncTask, FRHICommandList& RHICmdList)
			{
				FGraphicsPipelineStateInitializer PSO;
				ConfigurePipeline(RHICmdList, PSO, VertexShader.GetVertexShader(), PixelShader.GetPixelShader());
				// Every circle writes the same binary visibility value. Overlap is
				// therefore an order-independent OR with blending disabled.
				PSO.BlendState = TStaticBlendState<CW_RED>::GetRHI();
				PSO.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
				SetGraphicsPipelineState(RHICmdList, PSO, 0);
				SetShaderParameters(RHICmdList, VertexShader, VertexShader.GetVertexShader(), VisionPass->VSParameters);
				SetShaderParameters(RHICmdList, PixelShader, PixelShader.GetPixelShader(), VisionPass->PSParameters);
				RHICmdList.SetViewport(
					InputViewRect.Min.X,
					InputViewRect.Min.Y,
					0.0f,
					InputViewRect.Max.X,
					InputViewRect.Max.Y,
					1.0f);
				RHICmdList.SetScissorRect(
					true,
					InputViewRect.Min.X,
					InputViewRect.Min.Y,
					InputViewRect.Max.X,
					InputViewRect.Max.Y);
				RHICmdList.SetStreamSource(0, nullptr, 0);
				RHICmdList.DrawPrimitive(0, 2, InstanceCount);
				RHICmdList.SetScissorRect(false, 0, 0, 0, 0);
			});
	}
	else
	{
		AddClearRenderTargetPass(GraphBuilder, VisibilityMask, FLinearColor::Black);
	}

	FCompositePassParameters* CompositePass = GraphBuilder.AllocParameters<FCompositePassParameters>();
	CompositePass->RenderTargets[0] = Output.GetRenderTargetBinding();
	FMassBattleFrameFogCompositeVS::FParameters CompositeVS;
	CompositeVS.InputExtent = FVector2f(Extent.X, Extent.Y);
	CompositeVS.InputViewRectMin = FVector2f(InputViewRect.Min.X, InputViewRect.Min.Y);
	CompositeVS.InputViewRectSize = FVector2f(InputViewRect.Width(), InputViewRect.Height());
	FMassBattleFrameFogCompositePS::FParameters CompositePS;
	CompositePS.FogOpacity = FogOpacity_RenderThread;
	CompositePS.FogColorGrade = FogColorGrade_RenderThread;
	CompositePS.Debug = bDebug_RenderThread ? 1u : 0u;
	CompositePS.SceneColor = SceneColor.Texture;
	CompositePS.VisibilityMask = VisibilityMask;
	CompositePS.LinearSampler = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
	CompositePass->VSParameters = CompositeVS;
	CompositePass->PSParameters = CompositePS;

	TShaderMapRef<FMassBattleFrameFogCompositeVS> VertexShader(GetGlobalShaderMap(View.GetFeatureLevel()));
	TShaderMapRef<FMassBattleFrameFogCompositePS> PixelShader(GetGlobalShaderMap(View.GetFeatureLevel()));
	RDG_EVENT_SCOPE_STAT(GraphBuilder, MassBattleFrameFogComposite, "MassBattleFrameFog Composite");
	GraphBuilder.AddPass(
		RDG_EVENT_NAME("MassBattleFrameFog.Composite"),
		CompositePass,
		ERDGPassFlags::Raster,
		[CompositePass, VertexShader, PixelShader, OutputViewRect](FRDGAsyncTask, FRHICommandList& RHICmdList)
		{
			FGraphicsPipelineStateInitializer PSO;
			ConfigurePipeline(RHICmdList, PSO, VertexShader.GetVertexShader(), PixelShader.GetPixelShader());
			PSO.BlendState = TStaticBlendState<CW_RGBA, BO_Add, BF_One, BF_Zero>::GetRHI();
			PSO.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
			SetGraphicsPipelineState(RHICmdList, PSO, 0);
			SetShaderParameters(RHICmdList, VertexShader, VertexShader.GetVertexShader(), CompositePass->VSParameters);
			SetShaderParameters(RHICmdList, PixelShader, PixelShader.GetPixelShader(), CompositePass->PSParameters);
			RHICmdList.SetViewport(
				OutputViewRect.Min.X,
				OutputViewRect.Min.Y,
				0.0f,
				OutputViewRect.Max.X,
				OutputViewRect.Max.Y,
				1.0f);
			RHICmdList.SetScissorRect(
				true,
				OutputViewRect.Min.X,
				OutputViewRect.Min.Y,
				OutputViewRect.Max.X,
				OutputViewRect.Max.Y);
			RHICmdList.SetStreamSource(0, nullptr, 0);
			RHICmdList.DrawPrimitive(0, 2, 1);
			RHICmdList.SetScissorRect(false, 0, 0, 0, 0);
		});

	return MoveTemp(Output);
}
