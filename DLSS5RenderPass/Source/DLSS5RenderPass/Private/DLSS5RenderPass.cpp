//  Copyright MonsterGuoGuo. All Rights Reserved.2026

#include "DLSS5RenderPass.h"
#include "DLSS5SceneGuides.h"
#include "MoviePipeline.h"
#include "MoviePipelineImagePassBase.h"
#include "MoviePipelineOutputBuilder.h"
#include "MoviePipelineOutputSetting.h"
#include "MoviePipelinePrimaryConfig.h"
#include "MovieRenderOverlappedImage.h"
#include "MovieRenderPipelineCoreModule.h"
#include "ImagePixelData.h"
#include "Misc/ScopeExit.h"
#include "Camera/PlayerCameraManager.h"
#include "Engine/World.h"
#include "CanvasTypes.h"

#define LOCTEXT_NAMESPACE "DLSS5RenderPass"

// The engine accumulator can complete different frames on different worker threads.
class FDLSS5FrameMerger final : public MoviePipeline::IMoviePipelineOutputMerger
{
public:
	FDLSS5FrameMerger(UDLSS5RenderPass& InPass, TSharedRef<MoviePipeline::IMoviePipelineOutputMerger, ESPMode::ThreadSafe> InOutput)
		: Pass(InPass), Output(MoveTemp(InOutput))
	{
	}

	int32 GetNumPendingBeautyFrames()
	{
		FScopeLock Lock(&Mutex);
		return Frames.Num() + (bDraining ? 1 : 0);
	}

	void Register(const FImagePixelDataPayload& Payload)
	{
		FScopeLock Lock(&Mutex);
		FFrame& Frame = Frames.Emplace_GetRef();
		Frame.Number = Payload.SampleState.OutputState.OutputFrameNumber;
		Frame.Identifier = Payload.PassIdentifier;
		Frame.bCameraCut = Payload.SampleState.bCameraCut;
		Frame.Guides.SetNum(Payload.SampleState.TemporalSampleCount);
	}

	void StoreGuides(const FImagePixelDataPayload& Payload, TSharedPtr<FDLSS5SceneGuides, ESPMode::ThreadSafe> Guides)
	{
		FScopeLock Lock(&Mutex);
		if (FFrame* Frame = FindFrame(Payload))
		{
			Frame->Guides[Payload.SampleState.TemporalSampleIndex] = MoveTemp(Guides);
		}
	}

	virtual void OnCompleteRenderPassDataAvailable_AnyThread(TUniquePtr<FImagePixelData>&& PixelData) override
	{
		{
			FScopeLock Lock(&Mutex);
			if (bAbandoned)
			{
				return;
			}
			FFrame* Frame = FindFrame(*PixelData->GetPayload<FImagePixelDataPayload>());
			if (!ensure(Frame))
			{
				Output->OnCompleteRenderPassDataAvailable_AnyThread(MoveTemp(PixelData));
				return;
			}
			Frame->Color = MoveTemp(PixelData);
			if (bDraining)
			{
				return;
			}
			bDraining = true;
		}

		for (;;)
		{
			FFrame Current;
			{
				FScopeLock Lock(&Mutex);
				if (Frames.IsEmpty() || !Frames[0].Color)
				{
					bDraining = false;
					return;
				}
				Current = MoveTemp(Frames[0]);
				Frames.RemoveAt(0);
			}

			// Native evaluation waits for the render thread, which also stores scene guides.
			Process(Current);
			FScopeLock Lock(&Mutex);
			if (!bAbandoned)
			{
				Output->OnCompleteRenderPassDataAvailable_AnyThread(MoveTemp(Current.Color));
			}
		}
	}

	virtual FMoviePipelineMergerOutputFrame& QueueOutputFrame_GameThread(const FMoviePipelineFrameOutputState& State) override
	{
		return Output->QueueOutputFrame_GameThread(State);
	}

	virtual void OnSingleSampleDataAvailable_AnyThread(TUniquePtr<FImagePixelData>&& PixelData) override
	{
		Output->OnSingleSampleDataAvailable_AnyThread(MoveTemp(PixelData));
	}

	virtual void AbandonOutstandingWork() override
	{
		FScopeLock Lock(&Mutex);
		bAbandoned = true;
		Frames.Reset();
		Output->AbandonOutstandingWork();
	}

	virtual int32 GetNumOutstandingFrames() const override
	{
		return Output->GetNumOutstandingFrames();
	}

private:
	struct FFrame
	{
		int32 Number = INDEX_NONE;
		FMoviePipelinePassIdentifier Identifier;
		bool bCameraCut = false;
		TUniquePtr<FImagePixelData> Color;
		TArray<TSharedPtr<FDLSS5SceneGuides, ESPMode::ThreadSafe>> Guides;
	};

	FFrame* FindFrame(const FImagePixelDataPayload& Payload)
	{
		return Frames.FindByPredicate([&Payload](const FFrame& Frame)
		{
			return Frame.Number == Payload.SampleState.OutputState.OutputFrameNumber &&
				Frame.Identifier == Payload.PassIdentifier;
		});
	}

	void Process(FFrame& Frame)
	{
		const FIntPoint Size = Frame.Color->GetSize();
		const int32 PixelCount = Size.X * Size.Y;
		for (const auto& Guides : Frame.Guides)
		{
			if (!Guides || Guides->Size != Size || Guides->Pixels.Num() != PixelCount)
			{
				if (!bWarnedGuideUnavailable)
				{
					UE_LOG(LogMovieRenderPipeline, Warning, TEXT("[DLSS5RenderPass] Scene guides unavailable or misaligned. Returning original MRQ frames when guides are missing."));
					bWarnedGuideUnavailable = true;
				}
				Pass.LastFrameNumber = INDEX_NONE;
				return;
			}
		}
		if (Frame.Guides.IsEmpty())
		{
			return;
		}
		const bool bHasObjectVelocity = Frame.Guides.ContainsByPredicate([](const auto& Guides)
		{
			return Guides->bHasObjectVelocity;
		});
		if (!bHasObjectVelocity && !bWarnedVelocityUnavailable)
		{
			UE_LOG(LogMovieRenderPipeline, Warning, TEXT("[DLSS5RenderPass] Scene velocity texture unavailable. Using depth and camera reprojection for motion."));
			bWarnedVelocityUnavailable = true;
		}

		TArray<float> Motion;
		TArray<float> Depth;
		Motion.SetNumUninitialized(2 * PixelCount);
		Depth.SetNumUninitialized(PixelCount);
		const auto& LastSample = Frame.Guides.Last()->Pixels;
		for (int32 Index = 0; Index < PixelCount; ++Index)
		{
			const FVector2f Current(float(Index % Size.X), float(Index / Size.X));
			FVector2f Previous = Current;
			// Follow each subframe's backward field to reach the preceding output frame.
			for (int32 Step = Frame.Guides.Num() - 1; Step >= 0; --Step)
			{
				const int32 X = FMath::RoundToInt(Previous.X);
				const int32 Y = FMath::RoundToInt(Previous.Y);
				if (X < 0 || X >= Size.X || Y < 0 || Y >= Size.Y)
				{
					break;
				}
				const FVector4f& Sample = Frame.Guides[Step]->Pixels[Y * Size.X + X];
				Previous -= FVector2f(Sample.X, Sample.Y);
			}
			const FVector2f Displacement = Current - Previous;
			Motion[2 * Index] = Displacement.X;
			Motion[2 * Index + 1] = Displacement.Y;
			Depth[Index] = LastSample[Index].Z;
		}

		Pass.ApplyDLSSToPixelData(Frame.Color, Motion, Depth, Frame.bCameraCut);
	}

	UDLSS5RenderPass& Pass;
	TSharedRef<MoviePipeline::IMoviePipelineOutputMerger, ESPMode::ThreadSafe> Output;
	FCriticalSection Mutex;
	bool bDraining = false;
	bool bAbandoned = false;
	TArray<FFrame> Frames;
	bool bWarnedGuideUnavailable = false;
	bool bWarnedVelocityUnavailable = false;
};

UDLSS5RenderPass::UDLSS5RenderPass()
{
	// UMoviePipelineDeferredPassBase 构造函数已设置 PassIdentifier
}

FDLSS5Settings UDLSS5RenderPass::GetDLSS5Settings() const
{
	FDLSS5Settings Settings;
	Settings.bEnabled = bEnableDLSS5;
	Settings.Style = DLSS5Style;
	Settings.Intensity = DLSS5Intensity;
	Settings.LocalToneStrength = DLSS5LocalToneStrength;
	Settings.LocalStructureStrength = DLSS5LocalStructureStrength;
	Settings.SkinStructureStrength = DLSS5SkinStructureStrength;
	Settings.RuntimeDirectory = DLSS5RuntimeDirectory;
	return Settings;
}

void UDLSS5RenderPass::SetupImpl(const MoviePipeline::FMoviePipelineRenderPassInitSettings& InPassInitSettings)
{
	Super::SetupImpl(InPassInitSettings);

	CachedDLSS5Settings = GetDLSS5Settings();
	bUseStableEnhancement = bStabilizeEnhancement;
	if (CachedDLSS5Settings.bEnabled)
	{
		Layers.AddDefaulted_GetRef().Settings = CachedDLSS5Settings;
		for (const FDLSS5EffectLayer& Layer : AdditionalDLSS5Layers)
		{
			if (Layer.bEnabled)
			{
				FDLSS5Settings& Settings = Layers.AddDefaulted_GetRef().Settings;
				Settings.Style = Layer.Style;
				Settings.Intensity = Layer.Intensity;
				Settings.LocalToneStrength = Layer.LocalToneStrength;
				Settings.LocalStructureStrength = Layer.LocalStructureStrength;
				Settings.SkinStructureStrength = Layer.SkinStructureStrength;
			}
		}
		FrameMerger = MakeShared<FDLSS5FrameMerger, ESPMode::ThreadSafe>(*this, GetPipeline()->OutputBuilder.ToSharedRef());
	}
}

void UDLSS5RenderPass::TeardownImpl()
{
	Super::TeardownImpl();
	PendingGuides.Reset();
	FrameMerger.Reset();
	DLSSProcessor.Reset();
	bDLSSInitAttempted = false;
	LastFrameNumber = INDEX_NONE;
	LastShotIndex = INDEX_NONE;
	LastCamera.Reset();
	Layers.Empty();
	EvaluationFrameNumber = 0;
}

TSharedPtr<FSceneViewFamilyContext> UDLSS5RenderPass::CalculateViewFamily(
	FMoviePipelineRenderPassMetrics& Sample, IViewCalcPayload* OptPayload)
{
	TSharedPtr<FSceneViewFamilyContext> Family = Super::CalculateViewFamily(Sample, OptPayload);
	PendingGuides.Reset();
	if (FrameMerger && !Sample.bDiscardResult && Sample.GetTileCount() == 1 &&
		Sample.TileIndexes == FIntPoint::ZeroValue && Sample.SpatialSampleIndex == 0)
	{
		PendingGuides = FSceneViewExtensions::NewExtension<FDLSS5SceneGuides>(Sample.BackbufferSize);
		Family->ViewExtensions.Add(PendingGuides.ToSharedRef());
	}
	return Family;
}

void UDLSS5RenderPass::RenderSample_GameThreadImpl(const FMoviePipelineRenderPassMetrics& InSampleState)
{
	if (FrameMerger && !InSampleState.bDiscardResult && InSampleState.TemporalSampleIndex == 0 &&
		InSampleState.TileIndexes == FIntPoint::ZeroValue && InSampleState.SpatialSampleIndex == 0)
	{
		// Finish the previous output frame before submitting samples for the next one.
		constexpr int32 FrameLimit = 1;
		const int32 PendingFrames = FrameMerger->GetNumPendingBeautyFrames();
		if (PendingFrames >= FrameLimit)
		{
			UE_LOG(LogMovieRenderPipeline, Verbose,
				TEXT("[DLSS5RenderPass] Draining %d pending beauty frames before submitting more (limit %d)."),
				PendingFrames, FrameLimit);
			// Drain the surface queue before waiting: its final readback may otherwise depend on a later submission.
			// This runs between output frames, outside the render thread and outside the merger lock.
			WaitUntilTasksComplete();
		}
	}

	Super::RenderSample_GameThreadImpl(InSampleState);
}

void UDLSS5RenderPass::PostRendererSubmission(const FMoviePipelineRenderPassMetrics& InSampleState, const FMoviePipelinePassIdentifier InPassIdentifier, const int32 InSortingOrder, FCanvas& InCanvas)
{
	// If this was just to contribute to the history buffer, no need to go any further.
	if (InSampleState.bDiscardResult)
	{
		return;
	}

	// Draw letterboxing, except for 1 pixel outline for anti-aliasing purposes.
	// This extra pixel thickness will be done later after accumulating the last tile.

	MoviePipeline::FLetterboxData LetterboxData;

	APlayerCameraManager* PlayerCameraManager = GetPipeline()->GetWorld()->GetFirstPlayerController()->PlayerCameraManager;
	if(PlayerCameraManager && PlayerCameraManager->GetCameraCacheView().bConstrainAspectRatio)
	{
		const FMinimalViewInfo CameraCache = PlayerCameraManager->GetCameraCacheView();
		UMoviePipelineOutputSetting* OutputSettings = GetPipeline()->GetPipelinePrimaryConfig()->FindSetting<UMoviePipelineOutputSetting>();
		check(OutputSettings);

		// Taking overscan into account.
		const FIntPoint FullOutputSize = InSampleState.OverscannedResolution;

		const float OutputSizeAspectRatio = FullOutputSize.X / (float)FullOutputSize.Y;
		const float CameraAspectRatio = bAllowCameraAspectRatio ? CameraCache.AspectRatio : OutputSizeAspectRatio;

		const FIntPoint ConstrainedFullSize = CameraAspectRatio > OutputSizeAspectRatio ?
			FIntPoint(FullOutputSize.X, FMath::CeilToInt((double)FullOutputSize.X / (double)CameraAspectRatio)) :
			FIntPoint(FMath::CeilToInt(CameraAspectRatio * FullOutputSize.Y), FullOutputSize.Y);

		const FIntPoint TileViewMin = InSampleState.OverlappedOffset;
		const FIntPoint TileViewMax = TileViewMin + InSampleState.BackbufferSize;

		// Calculate camera ratio constrained rect.

		FIntPoint ConstrainedViewMin = (FullOutputSize - ConstrainedFullSize) / 2;
		FIntPoint ConstrainedViewMax = ConstrainedViewMin + ConstrainedFullSize;

		// When there is overlap, adjust the offsets to leave a 1-pixel margin around the active pixel area, so that
		// anti-aliasing is able to sample the original pixel during accumulation, instead of
		// the letterbox pixel which would otherwise darken the edges of the active area.
		LetterboxData.bDrawLetterboxBorder = InSampleState.OverlappedPad != FIntPoint::ZeroValue;
		LetterboxData.FrameActiveArea = FIntRect(ConstrainedViewMin, ConstrainedViewMax);

		// Clip it by the tile rect.

		ConstrainedViewMin = FIntPoint(FMath::Clamp(ConstrainedViewMin.X, TileViewMin.X, TileViewMax.X),
			FMath::Clamp(ConstrainedViewMin.Y, TileViewMin.Y, TileViewMax.Y));

		ConstrainedViewMax = FIntPoint(FMath::Clamp(ConstrainedViewMax.X, TileViewMin.X, TileViewMax.X),
			FMath::Clamp(ConstrainedViewMax.Y, TileViewMin.Y, TileViewMax.Y));

		// Difference between the clipped constrained rect and the tile rect

		const FIntPoint OffsetMin = ConstrainedViewMin - TileViewMin;
		const FIntPoint OffsetMax = TileViewMax - ConstrainedViewMax;

		const int32 AntiAliasMargin = LetterboxData.bDrawLetterboxBorder ? 1 : 0;

		const int32 LeftThickness   = FMath::Max(OffsetMin.X - AntiAliasMargin, 0);
		const int32 RightThickness  = FMath::Max(OffsetMax.X - AntiAliasMargin, 0);
		const int32 TopThickness    = FMath::Max(OffsetMin.Y - AntiAliasMargin, 0);
		const int32 BottomThickness = FMath::Max(OffsetMax.Y - AntiAliasMargin, 0);

		// These thicknesses will inform a later stage which pixels have been cleared out and that
		// should not be sampled.
		LetterboxData.LeftSamplePixelsClearedBeforeAccumulation = LeftThickness;
		LetterboxData.RightSamplePixelsClearedBeforeAccumulation = RightThickness;
		LetterboxData.TopSamplePixelsClearedBeforeAccumulation = TopThickness;
		LetterboxData.BottomSamplePixelsClearedBeforeAccumulation = BottomThickness;

		// Clear left
		if (LeftThickness > 0)
		{
			InCanvas.DrawTile(0, 0, LeftThickness, InSampleState.BackbufferSize.Y,
				0.0f, 0.0f, 1.0f, 1.0f, FLinearColor::Black, nullptr, false);
		}

		// Clear right
		if (RightThickness > 0)
		{
			InCanvas.DrawTile(InSampleState.BackbufferSize.X - RightThickness, 0, InSampleState.BackbufferSize.X, InSampleState.BackbufferSize.Y,
				0.0f, 0.0f, 1.0f, 1.0f, FLinearColor::Black, nullptr, false);
		}

		// Clear top
		if (TopThickness > 0)
		{
			InCanvas.DrawTile(0, 0, InSampleState.BackbufferSize.X, TopThickness,
				0.0f, 0.0f, 1.0f, 1.0f, FLinearColor::Black, nullptr, false);
		}

		// Clear bottom
		if (BottomThickness > 0)
		{
			InCanvas.DrawTile(0, InSampleState.BackbufferSize.Y - BottomThickness, InSampleState.BackbufferSize.X, InSampleState.BackbufferSize.Y,
				0.0f, 0.0f, 1.0f, 1.0f, FLinearColor::Black, nullptr, false);
		}

		InCanvas.Flush_GameThread(true);
	}

	// We have a pool of accumulators - we multi-thread the accumulation on the task graph, and for each frame,
	// the task has the previous samples as pre-reqs to keep the accumulation in order. However, each accumulator
	// can only work on one frame at a time, so we create a pool of them to work concurrently. This needs a limit
	// as large accumulations (16k) can take a lot of system RAM.
	TSharedPtr<FAccumulatorPool::FAccumulatorInstance, ESPMode::ThreadSafe> SampleAccumulator = nullptr;
	{
		SCOPE_CYCLE_COUNTER(STAT_MoviePipeline_WaitForAvailableAccumulator);
		SampleAccumulator = AccumulatorPool->BlockAndGetAccumulator_GameThread(InSampleState.OutputState.OutputFrameNumber, InPassIdentifier);
	}

	TSharedRef<FImagePixelDataPayload, ESPMode::ThreadSafe> FramePayload = MakeShared<FImagePixelDataPayload, ESPMode::ThreadSafe>();
	FramePayload->PassIdentifier = InPassIdentifier;
	FramePayload->SampleState = InSampleState;
	FramePayload->SortingOrder = InSortingOrder;

	TSharedPtr<FMoviePipelineSurfaceQueue, ESPMode::ThreadSafe> LocalSurfaceQueue = GetOrCreateSurfaceQueue(InSampleState.BackbufferSize, (IViewCalcPayload*)(&FramePayload.Get()));

	MoviePipeline::FImageSampleAccumulationArgs AccumulationArgs;
	{
		AccumulationArgs.OutputMerger = GetPipeline()->OutputBuilder;
		AccumulationArgs.ImageAccumulator = StaticCastSharedPtr<FImageOverlappedAccumulator>(SampleAccumulator->Accumulator);
		AccumulationArgs.bAccumulateAlpha = bAccumulatorIncludesAlpha;
		AccumulationArgs.LetterboxData = LetterboxData;
	}

	const bool bApplyDLSS = FrameMerger && InPassIdentifier.Name == PassIdentifier.Name;
	TSharedPtr<FDLSS5SceneGuides, ESPMode::ThreadSafe> Guides = MoveTemp(PendingGuides);
	TSharedPtr<FDLSS5FrameMerger, ESPMode::ThreadSafe> Merger;
	if (bApplyDLSS)
	{
		Merger = FrameMerger;
		if (FramePayload->IsFirstTile() && FramePayload->IsFirstTemporalSample())
		{
			Merger->Register(*FramePayload);
		}
		AccumulationArgs.OutputMerger = Merger;
	}

	auto Callback = [this, FramePayload, AccumulationArgs, SampleAccumulator](TUniquePtr<FImagePixelData>&& InPixelData)
	{
		const bool bFinalSample = FramePayload->IsLastTile() && FramePayload->IsLastTemporalSample();

		FMoviePipelineBackgroundAccumulateTask Task;
		// There may be other accumulations for this accumulator which need to be processed first
		Task.LastCompletionEvent = SampleAccumulator->TaskPrereq;

		FGraphEventRef Event = Task.Execute([PixelData = MoveTemp(InPixelData), AccumulationArgs, bFinalSample, SampleAccumulator]() mutable
		{
			MoviePipeline::AccumulateSample_TaskThread(MoveTemp(PixelData), AccumulationArgs);

			if (bFinalSample)
			{
				// Final sample has now been executed, break the pre-req chain and free the accumulator for reuse.
				SampleAccumulator->bIsActive = false;
				SampleAccumulator->TaskPrereq = nullptr;
			}
		});
		SampleAccumulator->TaskPrereq = Event;

		this->OutstandingTasks.Add(Event);
	};

	FRenderTarget* RenderTarget = InCanvas.GetRenderTarget();

	ENQUEUE_RENDER_COMMAND(CanvasRenderTargetResolveCommand)(
		[LocalSurfaceQueue, FramePayload, Callback, RenderTarget, Guides, Merger](FRHICommandListImmediate& RHICmdList) mutable
		{
			if (Guides && Merger)
			{
				Guides->Read_RenderThread(RHICmdList);
				Merger->StoreGuides(*FramePayload, Guides);
			}
			LocalSurfaceQueue->OnRenderTargetReady_RenderThread(RenderTarget->GetRenderTargetTexture(), FramePayload, MoveTemp(Callback));
		});

}

bool UDLSS5RenderPass::ApplyDLSSToPixelData(TUniquePtr<FImagePixelData>& InOutPixelData, TArrayView<float> Motion, TArrayView<float> Depth, bool bCameraCut)
{
	if (!InOutPixelData.IsValid())
	{
		return false;
	}


	const FIntPoint Size = InOutPixelData->GetSize();

	// 懒加载 DLSS 处理器（首个样本到达时初始化）
	if (!DLSSProcessor.IsValid() && !bDLSSInitAttempted)
	{
		bDLSSInitAttempted = true;
		DLSSProcessor = MakeUnique<FDLSS5NeuralRenderProcessor>();
		if (!DLSSProcessor->Initialize(Size.X, Size.Y, CachedDLSS5Settings))
		{
			UE_LOG(LogMovieRenderPipeline, Warning, TEXT("[DLSS5RenderPass] Initialization failed: %s. DLSS 5 will be skipped for this render."), *DLSSProcessor->GetLastError());
			DLSSProcessor.Reset();
			return false;
		}
		UE_LOG(LogMovieRenderPipeline, Log, TEXT("[DLSS5RenderPass] Native DLSS-NR configured at %dx%d with %d enabled layer(s)"), Size.X, Size.Y, Layers.Num());
	}

	if (!DLSSProcessor.IsValid())
	{
		return false;
	}

	const bool bSizeChanged = DLSSProcessor->GetWidth() != Size.X || DLSSProcessor->GetHeight() != Size.Y;
	if (bSizeChanged)
	{
		if (!DLSSProcessor->Resize(Size.X, Size.Y))
		{
			UE_LOG(LogMovieRenderPipeline, Warning, TEXT("[DLSS5RenderPass] Resize to %dx%d failed: %s"), Size.X, Size.Y, *DLSSProcessor->GetLastError());
			return false;
		}
	}

	const auto& Payload = *InOutPixelData->GetPayload<FImagePixelDataPayload>();
	const auto& State = Payload.SampleState.OutputState;
	const bool bResetHistory = bCameraCut || bSizeChanged || LastFrameNumber == INDEX_NONE ||
		State.OutputFrameNumber != LastFrameNumber + 1 || State.ShotIndex != LastShotIndex ||
		Payload.PassIdentifier.CameraName != LastCamera;
	UE_LOG(LogMovieRenderPipeline, Verbose, TEXT("[DLSS5RenderPass] Evaluate frame %d, shot %d, camera %s, reset=%d"),
		State.OutputFrameNumber, State.ShotIndex, *Payload.PassIdentifier.CameraName, bResetHistory);
	LastFrameNumber = INDEX_NONE;
	bool bProcessingFailed = true;
	ON_SCOPE_EXIT
	{
		if (!bProcessingFailed)
		{
			LastFrameNumber = State.OutputFrameNumber;
			LastShotIndex = State.ShotIndex;
			LastCamera = Payload.PassIdentifier.CameraName;
		}
	};

	// 统一提升为线性 Float32 处理，再按原格式写回
	switch (InOutPixelData->GetType())
	{
	case EImagePixelType::Float32:
	{
		TImagePixelData<FLinearColor>* LinearData = static_cast<TImagePixelData<FLinearColor>*>(InOutPixelData.Get());
		bProcessingFailed = !ProcessPixels(LinearData->Pixels, Size, Motion, Depth, bResetHistory, Payload.SampleState.TemporalSampleCount > 1);
		return !bProcessingFailed;
	}
	case EImagePixelType::Float16:
	{
		TImagePixelData<FFloat16Color>* HalfData = static_cast<TImagePixelData<FFloat16Color>*>(InOutPixelData.Get());
		TArray64<FLinearColor> LinearPixels;
		LinearPixels.SetNumUninitialized(HalfData->Pixels.Num());
		for (int64 i = 0; i < HalfData->Pixels.Num(); ++i)
		{
			LinearPixels[i] = FLinearColor(HalfData->Pixels[i]);
		}
		if (ProcessPixels(LinearPixels, Size, Motion, Depth, bResetHistory, Payload.SampleState.TemporalSampleCount > 1))
		{
			for (int64 i = 0; i < HalfData->Pixels.Num(); ++i)
			{
				HalfData->Pixels[i] = FFloat16Color(LinearPixels[i]);
			}
			bProcessingFailed = false;
			return true;
		}
		return false;
	}
	case EImagePixelType::Color:
	{
		TImagePixelData<FColor>* ColorData = static_cast<TImagePixelData<FColor>*>(InOutPixelData.Get());
		TArray64<FLinearColor> LinearPixels;
		LinearPixels.SetNumUninitialized(ColorData->Pixels.Num());
		for (int64 i = 0; i < ColorData->Pixels.Num(); ++i)
		{
			LinearPixels[i] = FLinearColor(ColorData->Pixels[i]);
		}
		if (ProcessPixels(LinearPixels, Size, Motion, Depth, bResetHistory, Payload.SampleState.TemporalSampleCount > 1))
		{
			for (int64 i = 0; i < ColorData->Pixels.Num(); ++i)
			{
				ColorData->Pixels[i] = LinearPixels[i].ToFColor(true);
			}
			bProcessingFailed = false;
			return true;
		}
		return false;
	}
	default:
		return false;
	}
}

bool UDLSS5RenderPass::ProcessPixels(TArray64<FLinearColor>& InOutPixels, const FIntPoint& InSize,
	TArrayView<float> Motion, TArrayView<float> Depth, bool bResetHistory, bool bMultipleTemporalSamples)
{
	const int64 PixelCount = (int64)InSize.X * InSize.Y;
	if (InSize.GetMin() <= 0 || InOutPixels.Num() < PixelCount ||
		Motion.Num() != PixelCount * 2 || Depth.Num() != PixelCount)
	{
		return false;
	}

	const uint64 FrameNumber = ++EvaluationFrameNumber;
	TArray64<uint8> InputRGBA8;
	TArray64<uint8> OutputRGBA8;
	InputRGBA8.SetNumUninitialized(PixelCount * 4);
	OutputRGBA8.SetNumUninitialized(PixelCount * 4);

	for (int32 LayerIndex = 0; LayerIndex < Layers.Num(); ++LayerIndex)
	{
		FLayerState& Layer = Layers[LayerIndex];
		for (int64 Index = 0; Index < PixelCount; ++Index)
		{
			const FColor Color = InOutPixels[Index].ToFColor(true);
			InputRGBA8[Index * 4 + 0] = Color.R;
			InputRGBA8[Index * 4 + 1] = Color.G;
			InputRGBA8[Index * 4 + 2] = Color.B;
			InputRGBA8[Index * 4 + 3] = Color.A;
		}

		const bool bResetLayer = bResetHistory || Layer.LastSuccessfulFrame + 1 != FrameNumber;
		if (!DLSSProcessor->ProcessFrame(InputRGBA8.GetData(), OutputRGBA8.GetData(), Motion, Depth,
			Layer.Settings, LayerIndex, FrameNumber, bResetLayer))
		{
			UE_LOG(LogMovieRenderPipeline, Warning, TEXT("[DLSS5RenderPass] ProcessFrame failed at layer %d/%d: %s"),
				LayerIndex + 1, Layers.Num(), *DLSSProcessor->GetLastError());
			// Keep the completed layers. A gap resets the failed layer and its dependents on their next evaluation.
			return LayerIndex > 0;
		}

		CompositeLayer(InOutPixels, InSize, Motion, Depth, InputRGBA8.GetData(), OutputRGBA8.GetData(),
			Layer.EnhancementHistory, bResetLayer, bMultipleTemporalSamples);
		Layer.LastSuccessfulFrame = FrameNumber;
		UE_LOG(LogMovieRenderPipeline, VeryVerbose, TEXT("[DLSS5RenderPass] Completed layer %d/%d, frame %llu, reset=%d"),
			LayerIndex + 1, Layers.Num(), static_cast<unsigned long long>(FrameNumber), bResetLayer);
	}
	return !Layers.IsEmpty();
}

void UDLSS5RenderPass::CompositeLayer(TArray64<FLinearColor>& InOutPixels, const FIntPoint& InSize,
	TArrayView<float> Motion, TArrayView<float> Depth, const uint8* InputRGBA8, const uint8* OutputRGBA8,
	TArray64<FEnhancementHistoryPixel>& EnhancementHistory, bool bResetHistory, bool bMultipleTemporalSamples)
{
	const int64 PixelCount = int64(InSize.X) * InSize.Y;
	// Decode the exact bytes sent to NGX so the enhancement contains no input quantization error.
	const auto DecodeRGB = [](const uint8* Pixel)
	{
		const FLinearColor Linear = FLinearColor::FromSRGBColor(FColor(Pixel[0], Pixel[1], Pixel[2], 255));
		return FVector3f(Linear.R, Linear.G, Linear.B);
	};

	if (!bUseStableEnhancement)
	{
		for (int64 Index = 0; Index < PixelCount; ++Index)
		{
			const FVector3f Enhanced = DecodeRGB(OutputRGBA8 + Index * 4);
			FLinearColor& Pixel = InOutPixels[Index];
			Pixel.R = Enhanced.X;
			Pixel.G = Enhanced.Y;
			Pixel.B = Enhanced.Z;
		}
		return;
	}

	const bool bHasHistory = !bResetHistory && EnhancementHistory.Num() == PixelCount;
	if (!bHasHistory)
	{
		EnhancementHistory.Empty();
	}
	const auto ConstrainChannel = [](float Original, float Delta)
	{
		// Fade out near the model input clipping point to avoid a step as a highlight crosses it.
		const float HighlightWeight = FMath::Clamp((1.0f - Original) * 16.0f, 0.0f, 1.0f);
		return Original < 0.0f ? 0.0f : FMath::Max(-Original, Delta * HighlightWeight);
	};
	TArray64<FEnhancementHistoryPixel> NextHistory;
	NextHistory.SetNumUninitialized(PixelCount);
	const float MotionReference = 0.02f * FMath::Max(InSize.X, InSize.Y);
	for (int64 Index = 0; Index < PixelCount; ++Index)
	{
		FLinearColor& Pixel = InOutPixels[Index];
		const FVector3f Beauty(Pixel.R, Pixel.G, Pixel.B);
		const float DeviceDepth = Depth[Index];
		FEnhancementHistoryPixel& Next = NextHistory[Index];
		Next = { Beauty, FVector3f::ZeroVector, DeviceDepth };
		if (!FMath::IsFinite(DeviceDepth) || DeviceDepth <= 0.0f || Beauty.ContainsNaN())
		{
			continue;
		}

		const FVector3f ModelInput = DecodeRGB(InputRGBA8 + Index * 4);
		const FVector3f ModelOutput = DecodeRGB(OutputRGBA8 + Index * 4);
		const FVector3f Delta = ModelOutput - ModelInput;
		const float Budget = 0.004f + 0.18f * FMath::Clamp(Beauty.GetMax(), 0.0f, 1.0f);
		const FVector2f Velocity(Motion[2 * Index], Motion[2 * Index + 1]);
		const float Speed = Velocity.Size();
		const float MotionWeight = FMath::IsFinite(Speed) ? 1.0f / (1.0f + Speed / MotionReference) : 0.0f;
		float CurrentWeight = bMultipleTemporalSamples ? MotionWeight * MotionWeight : MotionWeight;
		FVector3f Enhancement = Delta;
		if (bHasHistory)
		{
			const float PreviousX = float(Index % InSize.X) - Velocity.X;
			const float PreviousY = float(Index / InSize.X) - Velocity.Y;
			float Confidence = 0.0f;
			if (PreviousX >= 0.0f && PreviousX <= InSize.X - 1 &&
				PreviousY >= 0.0f && PreviousY <= InSize.Y - 1)
			{
				const int32 X = FMath::RoundToInt(PreviousX);
				const int32 Y = FMath::RoundToInt(PreviousY);
				const FEnhancementHistoryPixel& Previous = EnhancementHistory[int64(Y) * InSize.X + X];
				if (Previous.DeviceDepth > 0.0f && FMath::IsFinite(Previous.DeviceDepth) && !Previous.Beauty.ContainsNaN())
				{
					const float RelativeDepthChange = FMath::Abs(Previous.DeviceDepth - DeviceDepth)
						/ FMath::Max(Previous.DeviceDepth, DeviceDepth);
					const float ColorChange = (Beauty - Previous.Beauty).GetAbsMax();
					const float ColorThreshold = 0.025f + 0.20f * FMath::Max(Beauty.GetAbsMax(), Previous.Beauty.GetAbsMax());
					const float DepthConfidence = 1.0f - FMath::Clamp(RelativeDepthChange / 0.12f, 0.0f, 1.0f);
					const float ColorConfidence = 1.0f - FMath::Clamp(ColorChange / ColorThreshold, 0.0f, 1.0f);
					Confidence = DepthConfidence * ColorConfidence;
					const FVector3f HistoryOffset = (Previous.Enhancement - Delta).BoundToCube(Budget);
					Enhancement += HistoryOffset * (0.78f * Confidence * MotionWeight);
				}
			}
			CurrentWeight *= FMath::Lerp(bMultipleTemporalSamples ? 0.25f : 0.45f, 1.0f, Confidence);
		}

		Enhancement = Enhancement.BoundToCube(Budget * CurrentWeight);
		Enhancement.X = ConstrainChannel(Beauty.X, Enhancement.X);
		Enhancement.Y = ConstrainChannel(Beauty.Y, Enhancement.Y);
		Enhancement.Z = ConstrainChannel(Beauty.Z, Enhancement.Z);
		Next.Enhancement = Enhancement;
		Pixel.R += Enhancement.X;
		Pixel.G += Enhancement.Y;
		Pixel.B += Enhancement.Z;
	}
	EnhancementHistory = MoveTemp(NextHistory);
}

#undef LOCTEXT_NAMESPACE
