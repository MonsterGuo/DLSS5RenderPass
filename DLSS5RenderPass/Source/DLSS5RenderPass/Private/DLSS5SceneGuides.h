#pragma once

#include "CoreMinimal.h"
#include "RHIGPUReadback.h"
#include "SceneViewExtension.h"

class FDLSS5SceneGuides final : public FSceneViewExtensionBase
{
public:
    FDLSS5SceneGuides(const FAutoRegister& AutoRegister, FIntPoint InSize);
    virtual void PrePostProcessPass_RenderThread(FRDGBuilder& GraphBuilder,
        const FSceneView& View, const FPostProcessingInputs& Inputs) override;
    virtual bool IsActiveThisFrame_Internal(const FSceneViewExtensionContext&) const override { return false; }

    void Read_RenderThread(FRHICommandListImmediate& RHICmdList);

    const FIntPoint Size;
    TArray<FVector4f> Pixels;
    bool bHasObjectVelocity = false;

private:
    TUniquePtr<FRHIGPUTextureReadback> Readback;
};
