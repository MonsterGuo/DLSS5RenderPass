#include "DLSS5SceneGuides.h"

#include "GlobalShader.h"
#include "PostProcess/PostProcessInputs.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "SceneTexturesConfig.h"
#include "ShaderParameterStruct.h"

class FDLSS5GuideCS final : public FGlobalShader
{
    DECLARE_GLOBAL_SHADER(FDLSS5GuideCS);
    SHADER_USE_PARAMETER_STRUCT(FDLSS5GuideCS, FGlobalShader);

    BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
        SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
        SHADER_PARAMETER_RDG_TEXTURE(Texture2D, DepthTexture)
        SHADER_PARAMETER_RDG_TEXTURE(Texture2D, VelocityTexture)
        SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float4>, Output)
        SHADER_PARAMETER(FIntPoint, OutputSize)
        SHADER_PARAMETER(FIntPoint, ViewMin)
        SHADER_PARAMETER(FIntPoint, ViewSize)
        SHADER_PARAMETER(int32, HasVelocity)
        SHADER_PARAMETER(int32, ResetHistory)
    END_SHADER_PARAMETER_STRUCT()

    static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
    {
        return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::SM5);
    }
};

IMPLEMENT_GLOBAL_SHADER(FDLSS5GuideCS, "/DLSS5RenderPass/SceneGuides.usf", "MainCS", SF_Compute);

FDLSS5SceneGuides::FDLSS5SceneGuides(const FAutoRegister& AutoRegister, FIntPoint InSize)
    : FSceneViewExtensionBase(AutoRegister), Size(InSize)
{
}

void FDLSS5SceneGuides::PrePostProcessPass_RenderThread(FRDGBuilder& GraphBuilder,
    const FSceneView& View, const FPostProcessingInputs& Inputs)
{
    if (Readback || !Inputs.SceneTextures || Size.GetMin() <= 0)
    {
        return;
    }

    const auto& SceneTextures = Inputs.SceneTextures->GetParameters();
    FRDGTextureRef Depth = SceneTextures->SceneDepthTexture;
    FRDGTextureRef Velocity = SceneTextures->GBufferVelocityTexture;
    const FIntRect ViewRect = View.UnscaledViewRect;
    if (!Depth || Depth->Desc.Extent.GetMin() <= 1 || ViewRect.Size().GetMin() <= 0)
    {
        return;
    }

    bHasObjectVelocity = Velocity && Velocity->Desc.Extent == Depth->Desc.Extent;
    FRDGTextureRef Output = GraphBuilder.CreateTexture(FRDGTextureDesc::Create2D(Size,
        PF_A32B32G32R32F, FClearValueBinding::None, TexCreate_ShaderResource | TexCreate_UAV),
        TEXT("DLSS5.SceneGuides"));

    FDLSS5GuideCS::FParameters* Parameters = GraphBuilder.AllocParameters<FDLSS5GuideCS::FParameters>();
    Parameters->View = View.ViewUniformBuffer;
    Parameters->DepthTexture = Depth;
    Parameters->VelocityTexture = bHasObjectVelocity ? Velocity : Depth;
    Parameters->Output = GraphBuilder.CreateUAV(Output);
    Parameters->OutputSize = Size;
    Parameters->ViewMin = ViewRect.Min;
    Parameters->ViewSize = ViewRect.Size();
    Parameters->HasVelocity = bHasObjectVelocity;
    Parameters->ResetHistory = View.bCameraCut;

    TShaderMapRef<FDLSS5GuideCS> Shader(GetGlobalShaderMap(View.GetFeatureLevel()));
    FComputeShaderUtils::AddPass(GraphBuilder, RDG_EVENT_NAME("DLSS5 Scene Guides"), Shader,
        Parameters, FComputeShaderUtils::GetGroupCount(Size, 8));

    Readback = MakeUnique<FRHIGPUTextureReadback>(TEXT("DLSS5.SceneGuides"));
    AddEnqueueCopyPass(GraphBuilder, Readback.Get(), Output);
}

void FDLSS5SceneGuides::Read_RenderThread(FRHICommandListImmediate& RHICmdList)
{
    if (!Readback)
    {
        return;
    }
    if (!Readback->IsReady())
    {
        RHICmdList.SubmitAndBlockUntilGPUIdle();
    }
    if (Readback->IsReady())
    {
        int32 RowPitch = 0;
        int32 Height = 0;
        const FVector4f* Source = static_cast<const FVector4f*>(Readback->Lock(RowPitch, &Height));
        if (Source && RowPitch >= Size.X && Height >= Size.Y)
        {
            Pixels.SetNumUninitialized(Size.X * Size.Y);
            for (int32 Y = 0; Y < Size.Y; ++Y)
            {
                FMemory::Memcpy(Pixels.GetData() + Y * Size.X, Source + Y * RowPitch,
                    Size.X * sizeof(FVector4f));
            }
        }
        if (Source)
        {
            Readback->Unlock();
        }
    }
    Readback.Reset();
}
