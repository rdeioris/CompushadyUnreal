// Copyright 2023-2026 - Roberto De Ioris.

// Readback slots: non-blocking readback of a buffer with several copies in flight.
//
// EnqueueReadbackSlot() records, on the render thread, a copy of the buffer into the slot's staging
// buffer followed by a fresh GPU fence, and returns at once. IsReadbackSlotReady() polls that fence
// from the game thread, but only after the render thread has recorded the commands (the slot's
// FRenderCommandFence), so the game thread never reads the fence while the render thread writes it.
// MapReadbackSlotAndExecute() reads the copied bytes:
//  - fence signalled and an RHI that supports multithreading: the staging buffer is locked directly
//    on the game thread through the RHI. With the fence signalled the lock is only a map (no flush,
//    no GPU wait).
//  - otherwise (not ready and bWait, or no RHI multithreading): on the render thread, waiting for
//    that fence only, as MapReadAndExecuteSync does.

#include "CompushadyTypes.h"
#include "DynamicRHI.h"
#include "RHICommandList.h"
#include "RenderingThread.h"

namespace
{
	FCompushadyReadbackSlot* GetSlot(const TArray<TSharedPtr<FCompushadyReadbackSlot>>& Slots, const int32 Slot)
	{
		if (Slot < 0 || Slot >= Slots.Num() || !Slots[Slot].IsValid())
		{
			return nullptr;
		}
		return Slots[Slot].Get();
	}
}

bool UCompushadyResource::EnqueueReadbackSlot(const int32 Slot)
{
	check(IsInGameThread());

	if (!IsValidBuffer())
	{
		UE_LOG(LogCompushady, Error, TEXT("EnqueueReadbackSlot: the resource is not a valid buffer"));
		return false;
	}
	if (Slot < 0 || Slot >= MaxReadbackSlots)
	{
		UE_LOG(LogCompushady, Error, TEXT("EnqueueReadbackSlot: slot %d out of range [0, %d)"), Slot, MaxReadbackSlots);
		return false;
	}
	if (ReadbackSlots.Num() <= Slot)
	{
		ReadbackSlots.SetNum(Slot + 1);
	}
	if (!ReadbackSlots[Slot].IsValid())
	{
		ReadbackSlots[Slot] = MakeShared<FCompushadyReadbackSlot>();
	}

	FCompushadyReadbackSlot& ReadbackSlot = *ReadbackSlots[Slot];
	if (ReadbackSlot.bInFlight)
	{
		UE_LOG(LogCompushady, Error, TEXT("EnqueueReadbackSlot: slot %d is still in flight"), Slot);
		return false;
	}

	if (!ReadbackSlot.StagingBuffer.IsValid())
	{
		ReadbackSlot.StagingBuffer = RHICreateStagingBuffer();
	}
	// A fence can be written once: a fresh one per copy.
	ReadbackSlot.Fence = RHICreateGPUFence(TEXT("CompushadyReadbackSlot"));
	ReadbackSlot.Size = BufferRHIRef->GetSize();
	ReadbackSlot.bInFlight = true;

	ENQUEUE_RENDER_COMMAND(CompushadyEnqueueReadbackSlot)(
		[Buffer = BufferRHIRef, StagingBuffer = ReadbackSlot.StagingBuffer, Fence = ReadbackSlot.Fence, Size = ReadbackSlot.Size](FRHICommandListImmediate& RHICmdList)
		{
			RHICmdList.Transition(FRHITransitionInfo(Buffer, ERHIAccess::Unknown, ERHIAccess::CopySrc));
			RHICmdList.CopyToStagingBuffer(Buffer, StagingBuffer, 0, Size);
			RHICmdList.WriteGPUFence(Fence);
		});
	ReadbackSlot.RecordedFence.BeginFence();

	return true;
}

bool UCompushadyResource::IsReadbackSlotInFlight(const int32 Slot) const
{
	const FCompushadyReadbackSlot* ReadbackSlot = GetSlot(ReadbackSlots, Slot);
	return ReadbackSlot && ReadbackSlot->bInFlight;
}

bool UCompushadyResource::IsReadbackSlotReady(const int32 Slot) const
{
	check(IsInGameThread());

	const FCompushadyReadbackSlot* ReadbackSlot = GetSlot(ReadbackSlots, Slot);
	if (!ReadbackSlot || !ReadbackSlot->bInFlight || !ReadbackSlot->Fence.IsValid())
	{
		return false;
	}
	if (!ReadbackSlot->RecordedFence.IsFenceComplete())
	{
		return false;
	}
	return ReadbackSlot->Fence->Poll() && ReadbackSlot->Fence->NumPendingWriteCommands.GetValue() == 0;
}

bool UCompushadyResource::MapReadbackSlotAndExecute(const int32 Slot, TFunction<void(const void*, const int64)> InFunction, const bool bWait)
{
	check(IsInGameThread());

	FCompushadyReadbackSlot* ReadbackSlot = GetSlot(ReadbackSlots, Slot);
	if (!ReadbackSlot || !ReadbackSlot->bInFlight)
	{
		UE_LOG(LogCompushady, Error, TEXT("MapReadbackSlotAndExecute: slot %d has no copy in flight"), Slot);
		return false;
	}

	const bool bReady = IsReadbackSlotReady(Slot);
	if (!bReady && !bWait)
	{
		return false;
	}

	FStagingBufferRHIRef StagingBuffer = ReadbackSlot->StagingBuffer;
	FGPUFenceRHIRef Fence = ReadbackSlot->Fence;
	const uint32 Size = ReadbackSlot->Size;
	bool bSuccess = false;

	if (bReady && GRHISupportsMultithreading)
	{
		void* Data = GDynamicRHI->RHILockStagingBuffer(StagingBuffer.GetReference(), Fence.GetReference(), 0, Size);
		if (Data)
		{
			InFunction(Data, Size);
			GDynamicRHI->RHIUnlockStagingBuffer(StagingBuffer.GetReference());
			bSuccess = true;
		}
	}
	else
	{
		ENQUEUE_RENDER_COMMAND(CompushadyMapReadbackSlot)(
			[StagingBuffer, Fence, Size, &InFunction, &bSuccess](FRHICommandListImmediate& RHICmdList)
			{
				if (!Fence->Poll())
				{
					// Make sure the copy and the fence have been submitted, then wait for this fence only.
					RHICmdList.ImmediateFlush(EImmediateFlushType::FlushRHIThread);
					Fence->Wait(RHICmdList, FRHIGPUMask::GPU0());
				}
				void* Data = RHICmdList.LockStagingBuffer(StagingBuffer, Fence.GetReference(), 0, Size);
				if (Data)
				{
					InFunction(Data, Size);
					RHICmdList.UnlockStagingBuffer(StagingBuffer);
					bSuccess = true;
				}
			});
		FlushRenderingCommands();
	}

	if (!bSuccess)
	{
		UE_LOG(LogCompushady, Error, TEXT("MapReadbackSlotAndExecute: unable to map the staging buffer of slot %d"), Slot);
	}
	ReadbackSlot->bInFlight = false;
	ReadbackSlot->Fence.SafeRelease();
	return bSuccess;
}
