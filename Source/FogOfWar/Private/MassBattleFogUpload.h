#pragma once

#include "CoreMinimal.h"
#include "RHICommandList.h"
#include "RHIUtilities.h"

namespace MassBattleFog
{
	// The scene reads four R32 samples per observation. Slate reads a single RGBA entry.
	template <typename Element, typename Sample>
	void Upload(FRHICommandListImmediate& Commands, FReadBuffer& Buffer,
		const TCHAR* Name, EPixelFormat Format, const TArray<Sample>& Samples)
	{
		static_assert(sizeof(Sample) % sizeof(Element) == 0);
		// An empty frame has no instances. Keep the allocation for the next populated frame.
		if (Samples.IsEmpty())
		{
			return;
		}

		const uint32 Bytes = static_cast<uint32>(Samples.Num()) * sizeof(Sample);
		// Grow on a new high-water mark so a moving viewport can reuse the same GPU allocation.
		if (!Buffer.Buffer.IsValid() || Buffer.NumBytes < Bytes)
		{
			Buffer.Release();
			Buffer.Initialize(Commands, Name, sizeof(Element),
				FMath::RoundUpToPowerOfTwo(Bytes / static_cast<uint32>(sizeof(Element))), Format, BUF_Dynamic);
		}
		void* Destination = Commands.LockBuffer(Buffer.Buffer, 0, Bytes, RLM_WriteOnly);
		FMemory::Memcpy(Destination, Samples.GetData(), Bytes);
		Commands.UnlockBuffer(Buffer.Buffer);
	}
}
