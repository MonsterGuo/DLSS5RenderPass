#include "DLSS5NativeMRQProcessor.h"
#include "DLSS5NRRuntime.h"

#include "ID3D12DynamicRHI.h"
#include "Misc/ScopeExit.h"
#include "Misc/Paths.h"
#include "PixelFormat.h"
#include "RHIGPUReadback.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "HAL/Event.h"
#include "HAL/PlatformProcess.h"

namespace
{
	TAtomic<bool> GNativeSessionActive{false};

	BEGIN_SHADER_PARAMETER_STRUCT(FDLSS5MRQNativePassParameters, )
		RDG_TEXTURE_ACCESS(Color, ERHIAccess::SRVCompute)
		RDG_TEXTURE_ACCESS(Depth, ERHIAccess::SRVCompute)
		RDG_TEXTURE_ACCESS(Motion, ERHIAccess::SRVCompute)
		RDG_TEXTURE_ACCESS(Output, ERHIAccess::UAVCompute)
	END_SHADER_PARAMETER_STRUCT()

	FRDGTextureRef UploadGuide(FRDGBuilder& Graph, FRHICommandListImmediate& Cmd,
		const TCHAR* Name, FIntPoint Size, EPixelFormat Format, const void* Data)
	{
		const FTextureRHIRef Texture = Cmd.CreateTexture(FRHITextureCreateDesc::Create2D(
			Name, Size, Format).SetFlags(TexCreate_ShaderResource).SetInitialState(ERHIAccess::SRVMask));
		Cmd.UpdateTexture2D(Texture, 0, FUpdateTextureRegion2D(0, 0, 0, 0, Size.X, Size.Y),
			Size.X * GPixelFormats[Format].BlockBytes, static_cast<const uint8*>(Data));
		return RegisterExternalTexture(Graph, Texture, Name);
	}
}

FDLSS5NativeMRQProcessor::FDLSS5NativeMRQProcessor()
	: Runtime(MakeUnique<FDLSS5NRRuntime>())
{
}

FDLSS5NativeMRQProcessor::~FDLSS5NativeMRQProcessor()
{
	if (!bOwnsSession)
	{
		return;
	}

	// Process waits for completion before returning, so no feature is still in flight.
	Runtime->ReleaseAllFeaturesAfterGPUIdle();
	Runtime->Unload();
	GNativeSessionActive.Store(false);
}

bool FDLSS5NativeMRQProcessor::Initialize(const FString& InRuntimePath, FString& OutError)
{
	if (!IsRHID3D12())
	{
		OutError = TEXT("Native NGX requires D3D12.");
		return false;
	}
	if (!FPaths::FileExists(InRuntimePath))
	{
		OutError = FString::Printf(TEXT("Missing native NR runtime: %s"), *InRuntimePath);
		return false;
	}
	if (GNativeSessionActive.Exchange(true))
	{
		OutError = TEXT("Another MRQ job already owns the native NGX NR session.");
		return false;
	}
	bOwnsSession = true;
	RuntimePath = InRuntimePath;
	return true;
}

bool FDLSS5NativeMRQProcessor::Process(const uint8* Input, uint8* Output, FIntPoint Size,
	TArrayView<float> Motion, TArrayView<float> Depth, const FDLSS5NativeMRQSettings& Settings,
	uint64 HistoryKey, uint64 FrameNumber, bool bReset, FString& OutError)
{
	check(!IsInRenderingThread() && !IsInRHIThread());
	// NGX uses previous-minus-current pixels. The existing MRQ compositor uses the reverse.
	TArray<float> NativeMotion;
	NativeMotion.SetNumUninitialized(Motion.Num());
	for (int32 Index = 0; Index < Motion.Num(); ++Index)
	{
		NativeMotion[Index] = -Motion[Index];
	}
	const TArrayView<const float> MotionView(NativeMotion);
	FEvent* Done = FPlatformProcess::GetSynchEventFromPool();
	bool bSucceeded = false;
	ENQUEUE_RENDER_COMMAND(DLSS5NativeMRQEvaluate)(
		[this, Input, Output, Size, MotionView, Depth, Settings, HistoryKey, FrameNumber, bReset, Done, &OutError, &bSucceeded]
		(FRHICommandListImmediate& Cmd)
		{
			ON_SCOPE_EXIT { Done->Trigger(); };
			if (!Runtime->Load(RuntimePath))
			{
				OutError = Runtime->GetLastError();
				return;
			}

			FRDGBuilder Graph(Cmd);
			FDLSS5MRQNativePassParameters* Params = Graph.AllocParameters<FDLSS5MRQNativePassParameters>();
			Params->Color = UploadGuide(Graph, Cmd, TEXT("DLSS5.MRQ.Color"), Size, PF_R8G8B8A8, Input);
			Params->Depth = UploadGuide(Graph, Cmd, TEXT("DLSS5.MRQ.Depth"), Size, PF_R32_FLOAT, Depth.GetData());
			Params->Motion = UploadGuide(Graph, Cmd, TEXT("DLSS5.MRQ.Motion"), Size, PF_G32R32F, MotionView.GetData());
			Params->Output = Graph.CreateTexture(FRDGTextureDesc::Create2D(Size, PF_R8G8B8A8,
				FClearValueBinding::None, TexCreate_ShaderResource | TexCreate_UAV), TEXT("DLSS5.MRQ.Output"));

			const FGPUFenceRHIRef Fence = RHICreateGPUFence(TEXT("DLSS5.MRQ.FeatureComplete"));
			Graph.AddPass(RDG_EVENT_NAME("DLSS5 MRQ Native NGX"), Params,
				ERDGPassFlags::Compute | ERDGPassFlags::NeverCull,
				[this, Params, Size, Fence, Settings, HistoryKey, FrameNumber, bReset, &bSucceeded, &OutError](FRHIComputeCommandList& RHICmdList)
				{
					FRHITexture* Color = Params->Color->GetRHI();
					FRHITexture* DepthTexture = Params->Depth->GetRHI();
					FRHITexture* MotionTexture = Params->Motion->GetRHI();
					FRHITexture* OutputTexture = Params->Output->GetRHI();
					RHICmdList.EnqueueLambda(TEXT("DLSS5.MRQ.Evaluate"),
						[this, Color, DepthTexture, MotionTexture, OutputTexture, Size, Fence, Settings, HistoryKey, FrameNumber, bReset,
							&bSucceeded, &OutError](FRHICommandListBase& Executing)
						{
							ID3D12DynamicRHI* RHI = GetID3D12DynamicRHI();
							const uint32 DeviceIndex = RHI->RHIGetResourceDeviceIndex(OutputTexture);
							for (FRHITexture* Texture : {Color, DepthTexture, MotionTexture, OutputTexture})
							{
								RHI->RHIUpdateResourceResidency(Executing, DeviceIndex, Texture);
							}
							RHI->RHIFlushResourceBarriers(Executing, DeviceIndex);
							ID3D12GraphicsCommandList* NativeCmd = RHI->RHIGetGraphicsCommandList(Executing, DeviceIndex);
							if (NativeCmd && Runtime->EnsureInitialized(RHI->RHIGetDevice(DeviceIndex)))
							{
								FDLSS5NREvaluateDesc Desc;
								Desc.HistoryKey = HistoryKey;
								Desc.FrameNumber = FrameNumber;
								Desc.CompletionFence = Fence;
								Desc.CommandList = NativeCmd;
								Desc.Color = RHI->RHIGetResource(Color);
								Desc.Output = RHI->RHIGetResource(OutputTexture);
								Desc.Depth = RHI->RHIGetResource(DepthTexture);
								Desc.MotionVectors = RHI->RHIGetResource(MotionTexture);
								Desc.ColorRect = Desc.OutputRect = Desc.DepthRect = Desc.MotionRect = FIntRect(FIntPoint::ZeroValue, Size);
								Desc.bReset = bReset;
								Desc.Style = Settings.Style;
								Desc.Intensity = Settings.Intensity;
								Desc.LocalTone = Settings.LocalToneStrength;
								Desc.LocalStructure = Settings.LocalStructureStrength;
								Desc.SkinStructure = Settings.SkinStructureStrength;
								Desc.bAutoMask = false;
								bSucceeded = Runtime->Evaluate(Desc);
								RHI->RHIFinishExternalComputeWork(Executing, DeviceIndex, NativeCmd);
							}
							if (!bSucceeded)
							{
								OutError = Runtime->GetLastError();
								if (OutError.IsEmpty())
								{
									OutError = TEXT("Could not acquire the D3D12 command list for native NR.");
								}
							}
						});
					RHICmdList.WriteGPUFence(Fence);
					RHICmdList.EnqueueLambda(TEXT("DLSS5.MRQ.KeepFenceAlive"), [Fence](FRHICommandListBase&) {});
				});

			FRHIGPUTextureReadback Readback(TEXT("DLSS5.MRQ.Readback"));
			AddEnqueueCopyPass(Graph, &Readback, Params->Output);
			Graph.Execute();
			Cmd.SubmitAndBlockUntilGPUIdle();
			if (!bSucceeded)
			{
				return;
			}

			int32 Pitch = 0;
			int32 Height = 0;
			const uint8* Data = Readback.IsReady() ? static_cast<const uint8*>(Readback.Lock(Pitch, &Height)) : nullptr;
			bSucceeded = Data && Pitch >= Size.X && Height >= Size.Y;
			if (bSucceeded)
			{
				for (int32 Y = 0; Y < Size.Y; ++Y)
				{
					FMemory::Memcpy(Output + int64(Y) * Size.X * 4, Data + int64(Y) * Pitch * 4, int64(Size.X) * 4);
				}
			}
			else
			{
				OutError = TEXT("Native NR output readback failed.");
			}
			if (Data)
			{
				Readback.Unlock();
			}
		});
	Done->Wait();
	FPlatformProcess::ReturnSynchEventToPool(Done);
	return bSucceeded;
}
