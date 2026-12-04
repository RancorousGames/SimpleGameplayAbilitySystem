#pragma once

#include "CoreMinimal.h"
#include "Net/Serialization/FastArraySerializer.h"
#include "Net/Core/Trace/NetTrace.h"

// Game policy is supplied by the owning game module, not by SGAS. Unknown
// classes/tags must remain unknown rather than being inferred from a property name.
namespace SGASReceiverTrace
{
enum class EDomain : uint8 { Combat, Movement, Noncombat, SharedState, Header, Unknown, Invalid };
using FClassifier = EDomain (*)(const UScriptStruct*, const void*);
SIMPLEGAMEPLAYABILITYSYSTEM_API void SetClassifier(FClassifier Classifier);

#if UE_NET_TRACE_ENABLED
SIMPLEGAMEPLAYABILITYSYSTEM_API FNetTraceCollector* GetCollector(const FNetDeltaSerializeInfo& Params);
SIMPLEGAMEPLAYABILITYSYSTEM_API EDomain Classify(const UScriptStruct* Type, const void* Item);
SIMPLEGAMEPLAYABILITYSYSTEM_API void Emit(FNetTraceCollector* Collector, EDomain Domain, int64 Start, int64 End);

struct FSpan
{
    EDomain Domain;
    int64 Start;
    int64 End;
};

// Decorate the engine callback, never replace its serializer or change its
// wire format. The same reader and engine callback do all actual replication.
template<typename ItemType>
class TReceiverCallback final : public INetSerializeCB
{
public:
    TReceiverCallback(INetSerializeCB& InOriginal, TArray<ItemType>& InItems,
        FBitReader& InReader, TArray<FSpan>& InSpans)
        : Original(InOriginal), Items(InItems), Reader(InReader), Spans(InSpans) {}

    void NetSerializeStruct(FNetDeltaSerializeInfo& Params) override
    {
        const int64 Start = Reader.GetPosBits();
        Original.NetSerializeStruct(Params);
        // Full-item legacy FastArray path reads its int32 replication ID
        // immediately before calling NetSerializeStruct. No unmapped replay.
        if (Params.Reader == &Reader && Params.Struct == ItemType::StaticStruct() && !Reader.IsError())
            AddItem(static_cast<const ItemType*>(Params.Data), Start - 32, Reader.GetPosBits());
    }

    bool NetDeltaSerializeForFastArray(FFastArrayDeltaSerializeParams& Params) override
    {
        // Struct-delta path: ReceivedItem runs immediately after the int32
        // ID and before reading properties. At the next ID, the preceding
        // item's fields have been decoded. Keep an index, not a pointer:
        // adding the next element may reallocate the array.
        int32 PendingIndex = INDEX_NONE;
        int64 PendingStart = 0;
        auto Finish = [&](int64 End)
        {
            if (Items.IsValidIndex(PendingIndex))
                AddItem(&Items[PendingIndex], PendingStart, End);
        };
        FFastArrayDeltaSerializeParams Observed{
            Params.DeltaSerializeInfo, Params.ArraySerializer,
            Params.PreReplicatedRemove, Params.PostReplicatedAdd, Params.PostReplicatedChange,
            [&](void* Item, const FFastArrayDeltaSerializeParams&, uint32 Id)
            {
                const int64 Start = Reader.GetPosBits() - 32;
                Finish(Start);
                Params.ReceivedItem(Item, Params, Id);
                PendingIndex = static_cast<int32>(static_cast<ItemType*>(Item) - Items.GetData());
                PendingStart = Start;
            },
            Params.WriteChangedElements, Params.WriteBaseState,
            Params.ReadChangedElements, Params.ReadAddedElements,
            Params.ReadNumChanged, Params.ReadArrayReplicationKey
        };
        const bool bOk = Original.NetDeltaSerializeForFastArray(Observed);
        if (bOk && !Reader.IsError())
            Finish(Reader.GetPosBits());
        return bOk;
    }

    void GatherGuidReferencesForFastArray(FFastArrayDeltaSerializeParams& P) override
    { Original.GatherGuidReferencesForFastArray(P); }
    bool MoveGuidToUnmappedForFastArray(FFastArrayDeltaSerializeParams& P) override
    { return Original.MoveGuidToUnmappedForFastArray(P); }
    void UpdateUnmappedGuidsForFastArray(FFastArrayDeltaSerializeParams& P) override
    { Original.UpdateUnmappedGuidsForFastArray(P); }

private:
    void AddItem(const ItemType* Item, int64 Start, int64 End)
    {
        Spans.Add({Classify(ItemType::StaticStruct(), Item), Start, End});
    }
    INetSerializeCB& Original;
    TArray<ItemType>& Items;
    FBitReader& Reader;
    TArray<FSpan>& Spans;
};
#endif

template<typename ItemType, typename ArrayType>
bool DeltaSerialize(TArray<ItemType>& Items, FNetDeltaSerializeInfo& Params, ArrayType& Array)
{
#if UE_NET_TRACE_ENABLED
    if (FNetTraceCollector* Collector = GetCollector(Params))
    {
        FBitReader& Reader = *Params.Reader;
        const int64 Begin = Reader.GetPosBits();
        UE_NET_TRACE_SCOPE(SGASReceiverArrayPayload, Reader, Collector, ENetTraceVerbosity::Trace);

        // Audit the header using an independent reader copy. UE's
        // TFastArraySerializeHelper::ReadDeltaHeader reads four int32s
        // followed by NumDeletes int32 IDs. No mutation of the real reader.
        FBitReader Header(Reader);
        int32 ArrayKey = 0, BaseKey = 0, NumDeletes = 0, NumChanges = 0;
        Header << ArrayKey << BaseKey << NumDeletes << NumChanges;
        TArray<FSpan> Spans;
        const bool bHeaderValid = !Header.IsError() && NumDeletes >= 0 && NumChanges >= 0
            && int64(NumDeletes) * 32 <= Header.GetBitsLeft();
        if (bHeaderValid)
        {
            Spans.Add({EDomain::Header, Begin, Header.GetPosBits()});
            for (int32 I = 0; I < NumDeletes; ++I)
            {
                const int64 Start = Header.GetPosBits();
                int32 Id = 0;
                Header << Id;
                const ItemType* Item = Items.FindByPredicate([Id](const ItemType& Value)
                { return Value.ReplicationID == Id; });
                Spans.Add({Item ? Classify(ItemType::StaticStruct(), Item) : EDomain::Unknown,
                    Start, Header.GetPosBits()});
            }
        }

        INetSerializeCB* Original = Params.NetSerializeCB;
        TReceiverCallback<ItemType> Callback(*Original, Items, Reader, Spans);
        Params.NetSerializeCB = &Callback;
        const bool bOk = FFastArraySerializer::FastArrayDeltaSerialize<ItemType, ArrayType>(Items, Params, Array);
        Params.NetSerializeCB = Original;

        // Fail closed on any mismatch. No guessed item lengths, including
        // failed reads, unknown serializer formats or unmapped replays.
        bool bComplete = bOk && bHeaderValid && !Reader.IsError()
            && Spans.Num() == 1 + NumDeletes + NumChanges;
        int64 Next = Begin;
        for (const FSpan& Span : Spans)
        {
            bComplete &= Span.Start == Next && Span.End > Span.Start;
            Next = Span.End;
        }
        bComplete &= Next == Reader.GetPosBits() && Reader.GetBitsLeft() == 0;
        if (bComplete)
        {
            for (const FSpan& Span : Spans)
                Emit(Collector, Span.Domain, Span.Start, Span.End);
        }
        else
            Emit(Collector, EDomain::Invalid, Begin, Reader.GetPosBits());
        return bOk;
    }
#endif
    return FFastArraySerializer::FastArrayDeltaSerialize<ItemType, ArrayType>(Items, Params, Array);
}
}
