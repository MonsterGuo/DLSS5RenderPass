#pragma once

#include "CoreMinimal.h"

class FDLSS5NRRuntime;

struct FDLSS5NativeMRQSettings
{
	int32 Style = 0;
	float Intensity = 1.0f;
	float LocalToneStrength = 1.0f;
	float LocalStructureStrength = 1.0f;
	float SkinStructureStrength = 0.1f;
};

// The current MRQ boundary supplies a complete CPU frame. Keep this adapter synchronous
// so the accumulator cannot publish a frame before NGX and the readback have finished.
class DLSS5FORUE5_NVNGX_API FDLSS5NativeMRQProcessor
{
public:
	FDLSS5NativeMRQProcessor();
	~FDLSS5NativeMRQProcessor();

	bool Initialize(const FString& InRuntimePath, FString& OutError);
	bool Process(const uint8* Input, uint8* Output, FIntPoint Size, TArrayView<float> Motion,
		TArrayView<float> Depth, const FDLSS5NativeMRQSettings& Settings, uint64 HistoryKey,
		uint64 FrameNumber, bool bReset, FString& OutError);

private:
	TUniquePtr<FDLSS5NRRuntime> Runtime;
	FString RuntimePath;
	bool bOwnsSession = false;
};
