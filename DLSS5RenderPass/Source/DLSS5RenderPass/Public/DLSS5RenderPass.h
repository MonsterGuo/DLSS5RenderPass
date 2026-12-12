//  Copyright MonsterGuoGuo. All Rights Reserved.2026

#pragma once
#include "MoviePipelineDeferredPasses.h"
#include "DLSS5NeuralRender.h"
#include "DLSS5RenderPass.generated.h"

class FDLSS5SceneGuides;
class FDLSS5FrameMerger;

USTRUCT(BlueprintType)
struct FDLSS5EffectLayer
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DLSS 5 Neural Render")
	bool bEnabled = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DLSS 5 Neural Render", meta = (EditCondition = "bEnabled", ValidEnumValues = "Natural,Cinematic"))
	EDLSS5Style Style = EDLSS5Style::Natural;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DLSS 5 Neural Render", meta = (EditCondition = "bEnabled", ClampMin = "0.0", ClampMax = "1.0"))
	float Intensity = 0.25f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DLSS 5 Neural Render", meta = (EditCondition = "bEnabled", ClampMin = "0.0", ClampMax = "1.0"))
	float LocalToneStrength = 0.5f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DLSS 5 Neural Render", meta = (EditCondition = "bEnabled", ClampMin = "0.0", ClampMax = "1.0"))
	float LocalStructureStrength = 0.5f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DLSS 5 Neural Render", meta = (EditCondition = "bEnabled", ClampMin = "0.0", ClampMax = "1.0"))
	float SkinStructureStrength = 0.1f;
};

/** Applies neural rendering to the completed MRQ beauty frame. */
UCLASS(BlueprintType)
class UDLSS5RenderPass : public UMoviePipelineDeferredPassBase
{
	GENERATED_BODY()

public:
	UDLSS5RenderPass();

#if WITH_EDITOR
	virtual FText GetDisplayText() const override
	{
		return NSLOCTEXT("DLSS5RenderPass", "DLSS5RenderPass_Deferred", "DLSS5 Deferred Rendering");
	}
#endif

protected:
	virtual void SetupImpl(const MoviePipeline::FMoviePipelineRenderPassInitSettings& InPassInitSettings) override;
	virtual void TeardownImpl() override;
	virtual TSharedPtr<FSceneViewFamilyContext> CalculateViewFamily(FMoviePipelineRenderPassMetrics& InOutSampleState, IViewCalcPayload* OptPayload) override;
	virtual void RenderSample_GameThreadImpl(const FMoviePipelineRenderPassMetrics& InSampleState) override;
	virtual void PostRendererSubmission(const FMoviePipelineRenderPassMetrics& InSampleState, const FMoviePipelinePassIdentifier InPassIdentifier, const int32 InSortingOrder, FCanvas& InCanvas) override;

public:
	/** 获取 DLSS 5 神经渲染配置（从 UPROPERTY 转换为运行时结构体） */
	FDLSS5Settings GetDLSS5Settings() const;

private:
	friend class FDLSS5FrameMerger;
	bool ApplyDLSSToPixelData(TUniquePtr<FImagePixelData>& InOutPixelData,
		TArrayView<float> Motion, TArrayView<float> Depth, bool bCameraCut);
	bool ProcessPixels(TArray64<FLinearColor>& InOutPixels, const FIntPoint& InSize,
		TArrayView<float> Motion, TArrayView<float> Depth, bool bResetHistory, bool bMultipleTemporalSamples);

public:
	/** 是否启用 DLSS 5 神经渲染细节增强（同分辨率，在 MRQ 累积完成后处理） */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DLSS 5 Neural Render")
	bool bEnableDLSS5 = false;

	/** Preserve the original linear Beauty and stabilize the neural enhancement across frames. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DLSS 5 Neural Render", meta = (EditCondition = "bEnableDLSS5"))
	bool bStabilizeEnhancement = true;

	/** DLSS 5 渲染风格 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DLSS 5 Neural Render", meta = (EditCondition = "bEnableDLSS5"))
	EDLSS5Style DLSS5Style = EDLSS5Style::Cinematic;

	/** DLSS 强度 (0.0-1.0) */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DLSS 5 Neural Render", meta = (EditCondition = "bEnableDLSS5", ClampMin = "0.0", ClampMax = "1.0"))
	float DLSS5Intensity = 0.5f;

	/** 局部色调强度 (0.0-1.0) */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DLSS 5 Neural Render", meta = (EditCondition = "bEnableDLSS5", ClampMin = "0.0", ClampMax = "1.0"))
	float DLSS5LocalToneStrength = 0.5f;

	/** 局部结构强度 (0.0-1.0) */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DLSS 5 Neural Render", meta = (EditCondition = "bEnableDLSS5", ClampMin = "0.0", ClampMax = "1.0"))
	float DLSS5LocalStructureStrength = 0.5f;

	/** 皮肤结构强度 (0.0-1.0) */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DLSS 5 Neural Render", meta = (EditCondition = "bEnableDLSS5", ClampMin = "0.0", ClampMax = "1.0"))
	float DLSS5SkinStructureStrength = 0.1f;

	/** Enabled layers process the previous layer's result in list order. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DLSS 5 Neural Render", meta = (EditCondition = "bEnableDLSS5", TitleProperty = "Style"))
	TArray<FDLSS5EffectLayer> AdditionalDLSS5Layers;

	/** Directory containing nvngx_dlssnr.dll. Relative paths start from the project. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, AdvancedDisplay, Category = "DLSS 5 Neural Render", meta = (EditCondition = "bEnableDLSS5"))
	FString DLSS5RuntimeDirectory;

private:
	/** 当前 DLSS 配置快照（Setup 时缓存，供累积任务线程读取，避免访问 UObject） */
	FDLSS5Settings CachedDLSS5Settings;
	bool bUseStableEnhancement = true;

	struct FEnhancementHistoryPixel
	{
		FVector3f Beauty;
		FVector3f Enhancement;
		float DeviceDepth;
	};
	struct FLayerState
	{
		FDLSS5Settings Settings;
		TArray64<FEnhancementHistoryPixel> EnhancementHistory;
		uint64 LastSuccessfulFrame = 0;
	};

	void CompositeLayer(TArray64<FLinearColor>& Pixels, const FIntPoint& Size, TArrayView<float> Motion,
		TArrayView<float> Depth, const uint8* InputRGBA8, const uint8* OutputRGBA8,
		TArray64<FEnhancementHistoryPixel>& EnhancementHistory, bool bResetHistory, bool bMultipleTemporalSamples);

	TArray<FLayerState> Layers;
	uint64 EvaluationFrameNumber = 0;

	/** DLSS 处理器（懒加载，首个样本到达时初始化） */
	TUniquePtr<FDLSS5NeuralRenderProcessor> DLSSProcessor;

	/** DLSS 是否已尝试初始化（用于避免重复失败重试） */
	bool bDLSSInitAttempted = false;

	int32 LastFrameNumber = INDEX_NONE;
	int32 LastShotIndex = INDEX_NONE;
	FString LastCamera;
	TSharedPtr<FDLSS5FrameMerger, ESPMode::ThreadSafe> FrameMerger;
	TSharedPtr<FDLSS5SceneGuides, ESPMode::ThreadSafe> PendingGuides;
};
