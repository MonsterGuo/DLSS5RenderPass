//Copyright MonsterGuoGuo. All Rights Reserved.2026
#include "DLSS5NeuralRender.h"
#include "DLSS5NativeMRQProcessor.h"
#include "Misc/Paths.h"
#include "Interfaces/IPluginManager.h"

FDLSS5NeuralRenderProcessor::FDLSS5NeuralRenderProcessor()
{
}

FDLSS5NeuralRenderProcessor::~FDLSS5NeuralRenderProcessor()
{
	Shutdown();
}

FString FDLSS5NeuralRenderProcessor::ResolveRuntimeDirectory(const FDLSS5Settings& InSettings) const
{
	const FString OverrideDirectory = InSettings.RuntimeDirectory.TrimStartAndEnd();
	if (!OverrideDirectory.IsEmpty())
	{
		return FPaths::ConvertRelativePathToFull(FPaths::ProjectDir(), OverrideDirectory);
	}

	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("DLSS5RenderPass"));
	return Plugin.IsValid()
		? FPaths::ConvertRelativePathToFull(FPaths::Combine(Plugin->GetBaseDir(), TEXT("Binaries/Win64")))
		: FString();
}

bool FDLSS5NeuralRenderProcessor::Initialize(int32 InWidth, int32 InHeight, const FDLSS5Settings& Settings)
{
	if (InWidth <= 0 || InHeight <= 0)
	{
		LastError = TEXT("Invalid DLSS-NR resolution.");
		return false;
	}
	const FString Directory = ResolveRuntimeDirectory(Settings);
	if (Directory.IsEmpty())
	{
		LastError = TEXT("Could not resolve the native DLSS-NR runtime directory.");
		return false;
	}
	auto Processor = MakeUnique<FDLSS5NativeMRQProcessor>();
	if (!Processor->Initialize(FPaths::Combine(Directory, TEXT("nvngx_dlssnr.dll")), LastError))
	{
		return false;
	}
	NativeProcessor = MoveTemp(Processor);
	Width = InWidth;
	Height = InHeight;
	bReady = true;
	LastError.Reset();
	return true;
}

bool FDLSS5NeuralRenderProcessor::ProcessFrame(const uint8* Input, uint8* Output,
	TArrayView<float> Motion, TArrayView<float> Depth, const FDLSS5Settings& Settings,
	uint64 HistoryKey, uint64 FrameNumber, bool bReset)
{
	FScopeLock Lock(&ProcessMutex);
	const int64 PixelCount = int64(Width) * Height;
	if (!NativeProcessor || !Input || !Output || Motion.Num() != PixelCount * 2 || Depth.Num() != PixelCount)
	{
		LastError = TEXT("Invalid DLSS-NR session or frame buffers.");
		return false;
	}
	if (Settings.Style == EDLSS5Style::Style3)
	{
		LastError = TEXT("Native DLSS-NR supports Natural and Cinematic styles.");
		return false;
	}
	FDLSS5NativeMRQSettings NativeSettings;
	NativeSettings.Style = Settings.Style == EDLSS5Style::Cinematic ? 1 : 0;
	NativeSettings.Intensity = Settings.Intensity;
	NativeSettings.LocalToneStrength = Settings.LocalToneStrength;
	NativeSettings.LocalStructureStrength = Settings.LocalStructureStrength;
	NativeSettings.SkinStructureStrength = Settings.SkinStructureStrength;
	return NativeProcessor->Process(Input, Output, FIntPoint(Width, Height), Motion, Depth,
		NativeSettings, HistoryKey, FrameNumber, bReset, LastError);
}

bool FDLSS5NeuralRenderProcessor::Resize(int32 InWidth, int32 InHeight)
{
	FScopeLock Lock(&ProcessMutex);
	if (!NativeProcessor || InWidth <= 0 || InHeight <= 0)
	{
		LastError = TEXT("Invalid DLSS-NR session or resize dimensions.");
		return false;
	}
	Width = InWidth;
	Height = InHeight;
	return true;
}

void FDLSS5NeuralRenderProcessor::Shutdown()
{
	NativeProcessor.Reset();
	Width = 0;
	Height = 0;
	bReady = false;
}
